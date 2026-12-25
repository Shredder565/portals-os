/*
 * jsvm.c - runs byte code: values and strings, objects, the garbage collector
 * (mark and sweep; it runs only between instructions, and looks through the C
 * stack for whatever might be a pointer, so that native functions need no
 * bookkeeping), conversions, calls, generators and async functions.
 */
#include "js.h"
#include <setjmp.h>

/* ==== cells and garbage collection ========================================================== */
#define BLK 65536
#define BHDR 64
static const int cell_size[C_KINDS] = { 0, sizeof(JStr), sizeof(JObj), sizeof(JSym), sizeof(Env) };
static u32 bhash(uintptr_t p) { return (u32)(p >> 16) * 2654435761u >> 24; }
static void more_cells(RT *rt, int kind)
{
    if (!rt->btab[0] && !rt->blocks) {}
    int nb = rt->live > 4 ? 8 : 1;
    rt->live++;
    char *raw = wa(rt->m, (size_t)(nb + 1) * BLK), *b = (char *)(((uintptr_t)raw + BLK - 1) & ~(uintptr_t)(BLK - 1));
    for (int k = 0; k < nb; k++, b += BLK) {
        Block *h = (Block *)(void *)b;
        h->raw = k ? NULL : raw; h->kind = kind; h->csize = (cell_size[kind] + 15) & ~15; h->ncell = (BLK - BHDR) / h->csize;
        h->next = rt->blocks; rt->blocks = h;
        u32 s = bhash((uintptr_t)b);
        h->hnext = rt->btab[s]; rt->btab[s] = h;
        for (int i = h->ncell - 1; i >= 0; i--) { Cell *c = (Cell *)(void *)(b + BHDR + i * h->csize); c->kind = C_FREE; *(Cell **)(void *)(c + 1) = rt->freec[kind]; rt->freec[kind] = c; }
    }
}
static void *cell(RT *rt, int kind)
{
    if (!rt->freec[kind]) more_cells(rt, kind);
    Cell *c = rt->freec[kind];
    rt->freec[kind] = *(Cell **)(void *)(c + 1);
    memset(c, 0, (size_t)cell_size[kind]);
    c->kind = (u8)kind;
    rt->ncells++;
    return c;
}
static void mark_cell(RT *rt, Cell *c)
{
    if (!c || c->mark) return;
    c->mark = 1;
    if (c->kind == C_STR && !(((JStr *)c)->h.b & 1)) return;
    GROW(rt->m, rt->mark, rt->nmark, rt->capmark);
    rt->mark[rt->nmark++] = (JV)(uintptr_t)c;
}
void gc_push(RT *rt, JV v) { u64 t = TAG(v); if (t >= T_OBJ && t <= T_SYM) mark_cell(rt, PTR(v)); else if (t == T_INT && (v & 0xFFFFFFFFFFFFull) > 65536) mark_cell(rt, PTR(v)); }
static void mark_maybe(RT *rt, u64 w)                      /* is this a cell of ours? */
{
    u64 t = w >> 48;
    if (t && t < T_OBJ) return;
    uintptr_t p = (uintptr_t)(w & 0xFFFFFFFFFFFFull), b = p & ~(uintptr_t)(BLK - 1);
    if (!b) return;
    Block *h = rt->btab[bhash(b)];
    while (h && (uintptr_t)h != b) h = h->hnext;
    if (!h || p - b < BHDR) return;
    int i = (int)(p - b - BHDR) / h->csize;
    if (i >= h->ncell) return;
    Cell *c = (Cell *)(void *)((char *)h + BHDR + i * h->csize);
    if (c->kind != C_FREE) mark_cell(rt, c);
}
__attribute__((no_sanitize_address, noinline)) static void mark_stack(RT *rt)
{
    jmp_buf jb;
    if (setjmp(jb)) return;                                /* the registers onto the stack */
    volatile u64 here = 0;
    uintptr_t a = (uintptr_t)&here, j = (uintptr_t)&jb, z = (uintptr_t)rt->m->stack;
    if (j < a) a = j;
    for (a &= ~(uintptr_t)7; a < z; a += 8) mark_maybe(rt, *(volatile u64 *)a);
}
static void mark_frame(RT *rt, Frame *f)
{
    if (f->callee) mark_cell(rt, &f->callee->h);
    gc_push(rt, f->self); gc_push(rt, f->newt); gc_push(rt, f->res);
    if (f->env) mark_cell(rt, &f->env->h);
}
static void drain(RT *rt)
{
    while (rt->nmark) {
        Cell *c = (Cell *)(uintptr_t)rt->mark[--rt->nmark];
        switch (c->kind) {
        case C_STR: { JStr *s = (JStr *)c; if (s->h.b & 1) { mark_cell(rt, &s->u.rope.l->h); mark_cell(rt, &s->u.rope.r->h); } break; }
        case C_SYM: if (((JSym *)c)->desc) mark_cell(rt, &((JSym *)c)->desc->h); break;
        case C_ENV: { Env *e = (Env *)c; if (e->up) mark_cell(rt, &e->up->h); for (u32 i = 0; i < e->h.x; i++) gc_push(rt, e->v[i]); break; }
        case C_OBJ: {
            JObj *o = (JObj *)c;
            if (o->proto) mark_cell(rt, &o->proto->h);
            for (u32 i = 0; i < o->np; i++) if (o->props[i].key) { gc_push(rt, o->props[i].key); gc_push(rt, o->props[i].v); }
            gc_push(rt, o->v);
            if (CLS(o) == O_FUNC) { if (o->u2) mark_cell(rt, (Cell *)o->u2); if (o->arr) mark_cell(rt, (Cell *)(void *)o->arr); }
            else { u32 n = imin((int)imin((int)(o->alen > 0x7FFFFFFF ? 0x7FFFFFFF : o->alen), (int)o->acap), 0x7FFFFFFF); for (u32 i = 0; i < n; i++) gc_push(rt, o->arr[i]); }
            if (CLS(o) == O_GEN && o->u) { Gen *g = o->u; mark_frame(rt, &g->f); gc_push(rt, g->send); gc_push(rt, g->ret); if (g->promise) mark_cell(rt, &g->promise->h); for (int i = 0; i < g->nregs; i++) mark_maybe(rt, g->regs[i]); for (int i = 0; i < g->f.argc; i++) gc_push(rt, g->args[i]); }
            else if (CLS(o) >= O_DATE) lib_mark(rt, o);
            break;
        }
        }
    }
}
static u32 ihash(const u16 *s, u32 n) { u32 h = 2166136261u; for (u32 i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u; return h ^ h >> 15; }
static void finalize(RT *rt, Cell *c)
{
    if (c->kind == C_STR) { if (c->b & 2) wf(rt->m, ((JStr *)c)->s); }
    else if (c->kind == C_ENV) { Env *e = (Env *)c; if (e->v != e->in) wf(rt->m, e->v); }
    else if (c->kind == C_OBJ) {
        JObj *o = (JObj *)c;
        wf(rt->m, o->props);
        if (CLS(o) != O_FUNC) wf(rt->m, o->arr);
        if (CLS(o) == O_GEN && o->u) { Gen *g = o->u; wf(rt->m, g->regs); wf(rt->m, g->args); wf(rt->m, g); }
        else if (CLS(o) >= O_DATE) lib_finalize(rt, o);
    }
}
void js_dom_roots(RT *rt);
void js_dom_sweep(RT *rt);
void js_gc(RT *rt)
{
    rt->gcs++;
    rt->nmark = 0;
    for (int i = 0; i < PR_COUNT; i++) if (rt->proto[i]) mark_cell(rt, &rt->proto[i]->h);
    for (int i = 0; i < A_COUNT; i++) gc_push(rt, rt->atom[i]);
    for (int i = 0; i < Y_COUNT; i++) gc_push(rt, rt->sym[i]);
    for (int i = 0; i < 256; i++) gc_push(rt, rt->small[i]);
    if (rt->global) mark_cell(rt, &rt->global->h);
    if (rt->lex) mark_cell(rt, &rt->lex->h);
    if (rt->symreg) mark_cell(rt, &rt->symreg->h);
    gc_push(rt, rt->exc); gc_push(rt, rt->newt); gc_push(rt, rt->throw_type);
    for (Fn *f = rt->fns; f; f = f->all) { for (int i = 0; i < f->nk; i++) gc_push(rt, f->k[i]); gc_push(rt, f->name); }
    for (Job *j = rt->jobs; j; j = j->next) { gc_push(rt, j->a); gc_push(rt, j->b); gc_push(rt, j->c); gc_push(rt, j->d); }
    for (int i = 0; i < rt->nroots; i++) gc_push(rt, rt->roots[i]);
    for (int i = 0; i < rt->stkat; i++) mark_maybe(rt, rt->stk[i]);
    for (Frame *f = rt->top; f; f = f->prev) { mark_frame(rt, f); }
    mark_stack(rt);
    js_dom_roots(rt);
    drain(rt);
    /* the table of interned strings holds them only as long as someone else does */
    for (int i = 0; i < rt->capintern; i++) if (rt->intern[i] && !rt->intern[i]->h.mark) { rt->intern[i] = NULL; rt->nintern--; }
    if (rt->capintern) {
        JStr **old = rt->intern;
        rt->intern = wan(rt->m, (size_t)rt->capintern, sizeof(JStr *));
        for (int i = 0; i < rt->capintern; i++) if (old[i]) { u32 h = old[i]->hash & (u32)(rt->capintern - 1); while (rt->intern[h]) h = (h + 1) & (u32)(rt->capintern - 1); rt->intern[h] = old[i]; }
        wf(rt->m, old);
    }
    js_dom_sweep(rt);
    int alive = 0;
    for (int k = 0; k < C_KINDS; k++) rt->freec[k] = NULL;
    for (Block *b = rt->blocks; b; b = b->next) for (int i = b->ncell - 1; i >= 0; i--) {
        Cell *c = (Cell *)(void *)((char *)b + BHDR + i * b->csize);
        if (c->kind != C_FREE) { if (c->mark) { c->mark = 0; alive++; continue; } finalize(rt, c); c->kind = C_FREE; }
        *(Cell **)(void *)(c + 1) = rt->freec[b->kind]; rt->freec[b->kind] = c;
    }
    rt->ncells = 0;
    rt->gc_step = 60000 + (size_t)alive;                   /* cells until the next time */
    rt->gc_at = rt->m->used + rt->m->used / 2 + 8 * 1024 * 1024;
}
static inline void safe(RT *rt) { if ((size_t)rt->ncells > rt->gc_step || rt->m->used > rt->gc_at) js_gc(rt); }
void js_root(RT *rt, JV v) { GROW(rt->m, rt->roots, rt->nroots, rt->caproots); rt->roots[rt->nroots++] = v; }

/* ==== strings ============================================================================== */
#define MAX_STR (1 << 27)
static JStr *str_raw(RT *rt, u32 n)                        /* room for n characters */
{
    JStr *s = cell(rt, C_STR);
    s->len = n;
    if (n <= COUNT(s->u.in)) s->s = s->u.in; else { s->s = wa(rt->m, (size_t)n * 2); s->h.b = 2; }
    return s;
}
JStr *str_new(RT *rt, const u16 *p, int n) { if (n == 1 && p[0] < 256 && rt->small[p[0]]) return STR(rt->small[p[0]]); JStr *s = str_raw(rt, (u32)n); if (n) memcpy(s->s, p, (size_t)n * 2); return s; }
JV str_u16(RT *rt, const u16 *p, int n) { return mk_str(str_new(rt, p, n)); }
JV str_u8(RT *rt, const char *p, int n)
{
    int ascii = 1;
    for (int i = 0; i < n && ascii; i++) ascii = !((u8)p[i] & 0x80);
    if (ascii) { if (n == 1) return rt->small[(u8)p[0]]; JStr *s = str_raw(rt, (u32)n); for (int i = 0; i < n; i++) s->s[i] = (u8)p[i]; return mk_str(s); }
    int k;
    u16 *u = to_utf16(rt->m, p, n, &k);
    JV v = str_u16(rt, u, k);
    wf(rt->m, u);
    return v;
}
JV str_c(RT *rt, const char *s) { return str_u8(rt, s, (int)strlen(s)); }
JStr *flat(RT *rt, JStr *s)
{
    if (!(s->h.b & 1)) return s;
    u16 *o = wa(rt->m, (size_t)s->len * 2 + 2);
    u32 at = s->len;
    JStr **st = NULL;                                      /* right to left, with a stack of the left halves */
    int n = 0, cap = 0;
    JStr *q = s;
    for (;;) {
        while (q->h.b & 1) { GROW(rt->m, st, n, cap); st[n++] = q->u.rope.l; q = q->u.rope.r; }
        at -= q->len;
        memcpy(o + at, q->s, (size_t)q->len * 2);
        if (!n) break;
        q = st[--n];
    }
    wf(rt->m, st);
    s->h.b = 2; s->s = o;
    return s;
}
JV str_cat(RT *rt, JV a, JV b)
{
    JStr *x = STR(a), *y = STR(b);
    if (!x->len) return b;
    if (!y->len) return a;
    if (x->len > MAX_STR - y->len) return RANGE_ERR("Invalid string length");
    u32 n = x->len + y->len;
    if (n <= 24) { JStr *s = str_raw(rt, n); x = flat(rt, x); y = flat(rt, y); memcpy(s->s, x->s, (size_t)x->len * 2); memcpy(s->s + x->len, y->s, (size_t)y->len * 2); return mk_str(s); }
    JStr *s = cell(rt, C_STR);
    s->len = n; s->h.b = 1; s->u.rope.l = x; s->u.rope.r = y;
    return mk_str(s);
}
JStr *intern(RT *rt, JStr *s)
{
    if (s->h.a) return s;
    flat(rt, s);
    if (!s->hash) s->hash = ihash(s->s, s->len) | 1;
    if ((rt->nintern + 1) * 2 > rt->capintern) {
        int oc = rt->capintern;
        JStr **old = rt->intern;
        rt->capintern = oc ? oc * 2 : 2048;
        rt->intern = wan(rt->m, (size_t)rt->capintern, sizeof(JStr *));
        for (int i = 0; i < oc; i++) if (old[i]) { u32 h = old[i]->hash & (u32)(rt->capintern - 1); while (rt->intern[h]) h = (h + 1) & (u32)(rt->capintern - 1); rt->intern[h] = old[i]; }
        wf(rt->m, old);
    }
    u32 h = s->hash & (u32)(rt->capintern - 1);
    for (JStr *q; (q = rt->intern[h]); h = (h + 1) & (u32)(rt->capintern - 1)) if (q->hash == s->hash && q->len == s->len && !memcmp(q->s, s->s, (size_t)s->len * 2)) return q;
    s->h.a = 1;
    rt->intern[h] = s; rt->nintern++;
    return s;
}
JV intern_u16(RT *rt, const u16 *p, int n)
{
    if (rt->capintern) { u32 hv = ihash(p, (u32)n) | 1, h = hv & (u32)(rt->capintern - 1); for (JStr *q; (q = rt->intern[h]); h = (h + 1) & (u32)(rt->capintern - 1)) if (q->hash == hv && (int)q->len == n && !memcmp(q->s, p, (size_t)n * 2)) return mk_str(q); }
    return mk_str(intern(rt, str_new(rt, p, n)));
}
JV intern_c(RT *rt, const char *s)
{
    u16 b[64];
    int n = 0;
    while (s[n] && n < 64 && !((u8)s[n] & 0x80)) { b[n] = (u8)s[n]; n++; }
    return s[n] ? mk_str(intern(rt, STR(str_c(rt, s)))) : intern_u16(rt, b, n);
}
char *to_u8(RT *rt, JV v, int *n) { if (!is_str(v)) v = is_exc(v) ? rt->atom[A_empty] : to_str(rt, v); if (!is_str(v)) v = rt->atom[A_empty]; JStr *s = flat(rt, STR(v)); return from_utf16(rt->m, s->s, (int)s->len, n); }
int str_cmp(RT *rt, JStr *a, JStr *b) { a = flat(rt, a); b = flat(rt, b); u32 n = a->len < b->len ? a->len : b->len; for (u32 i = 0; i < n; i++) if (a->s[i] != b->s[i]) return a->s[i] < b->s[i] ? -1 : 1; return a->len < b->len ? -1 : a->len > b->len; }
int str_eq(RT *rt, JStr *a, JStr *b) { if (a == b) return 1; if (a->len != b->len || (a->h.a && b->h.a)) return 0; a = flat(rt, a); b = flat(rt, b); return !memcmp(a->s, b->s, (size_t)a->len * 2); }
JV sym_new(RT *rt, const char *d) { JSym *s = cell(rt, C_SYM); if (d) s->desc = STR(str_c(rt, d)); return MK(T_SYM, s); }

/* ==== errors ================================================================================= */
static int line_at(const Fn *f, int pc) { int l = f->line; for (int i = 0; i + 1 < f->nlines; i += 2) { if (f->lines[i] > pc) break; l = f->lines[i + 1]; } return l; }
JV js_throw(RT *rt, JV v) { rt->exc = v; return EXC; }
static void add_stack(RT *rt, JObj *e)
{
    Buf b = { rt->m, NULL, 0, 0 };
    int k = 0;
    for (Frame *f = rt->top; f && k < 10; f = f->prev, k++) {
        char *n = is_str(f->fn->name) ? to_u8(rt, f->fn->name, NULL) : NULL;
        bfmt(&b, "%s    at %.80s (%.200s:%d)", k ? "\n" : "", n && *n ? n : "<anonymous>", f->fn->src && f->fn->src->url ? f->fn->src->url : "script", line_at(f->fn, f->pc));
        wf(rt->m, n);
    }
    def(rt, e, "stack", str_c(rt, bdone(&b)), PF_W | PF_C);
    wf(rt->m, b.p);
}
JV throw_err(RT *rt, int proto, const char *fmt, ...)
{
    char t[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    JObj *e = new_obj(rt, O_ERROR, rt->proto[proto]);
    def(rt, e, "message", str_c(rt, t), PF_W | PF_C);
    add_stack(rt, e);
    return js_throw(rt, mk_obj(e));
}
void js_err_stack(RT *rt, JObj *e) { add_stack(rt, e); }
JV js_kill(RT *rt, const char *why) { rt->killed = 1; rt->kill_why = why; rt->exc = str_c(rt, why); return EXC; }
int js_poll(RT *rt)
{
    rt->ticks = 20000;
    if (rt->killed) { rt->exc = str_c(rt, rt->kill_why); return 1; }
    Page *p = rt->pg;
    if (p->host.now(p->host.ctx) > rt->deadline) { js_kill(rt, "The script took too long and was stopped"); return 1; }
    if (p->host.poll && p->host.poll(p->host.ctx, p)) { js_kill(rt, "The script was stopped"); return 1; }
    return 0;
}

/* ==== objects =================================================================================== */
JObj *new_obj(RT *rt, int cls, JObj *proto) { JObj *o = cell(rt, C_OBJ); o->h.a = (u8)cls; o->proto = proto; o->v = UNDEF; return o; }
JObj *new_plain(RT *rt) { return new_obj(rt, O_OBJECT, rt->proto[PR_OBJECT]); }
static void arr_room(RT *rt, JObj *a, u32 n)               /* places for n elements; new ones are holes */
{
    if (n <= a->acap) return;
    u32 c = a->acap + a->acap / 2 + 4;
    if (c < n) c = n;
    a->arr = wr(rt->m, a->arr, (size_t)c * sizeof(JV));
    for (u32 i = a->acap; i < c; i++) a->arr[i] = EMPTY;
    a->acap = c;
}
JObj *new_array(RT *rt, int n) { JObj *a = new_obj(rt, O_ARRAY, rt->proto[PR_ARRAY]); if (n > 0) arr_room(rt, a, (u32)n); return a; }
JV arr_push(RT *rt, JObj *a, JV v) { if (a->alen >= (1u << 26)) return RANGE_ERR("The array is too long"); if (a->alen >= a->acap) arr_room(rt, a, a->alen + 1); a->arr[a->alen++] = v; return UNDEF; }
static u32 khash(JV k) { return (u32)(k >> 4) * 2654435761u >> 8; }
static int *hash_of(JObj *o) { return o->hash; }
static void rehash(RT *rt, JObj *o, u32 cap)               /* drops deleted ones; new capacity (a power of two) */
{
    int hs = cap > 8 ? (int)cap * 2 : 0;
    Prop *p = wa(rt->m, (size_t)cap * sizeof(Prop) + (size_t)hs * sizeof(int));
    u32 n = 0;
    for (u32 i = 0; i < o->np; i++) if (o->props[i].key) p[n++] = o->props[i];
    wf(rt->m, o->props);
    o->props = p; o->np = o->live = n; o->cap = cap;
    o->hash = hs ? (int *)(void *)(p + cap) : NULL;
    if (hs) for (u32 i = 0; i < n; i++) { u32 h = khash(p[i].key) & (u32)(hs - 1); while (o->hash[h]) h = (h + 1) & (u32)(hs - 1); o->hash[h] = (int)i + 1; }
}
static void materialize(RT *rt, JObj *o);
static inline Prop *raw_own(JObj *o, JV key)
{
    int *hs = hash_of(o);
    if (!hs) { for (u32 i = 0; i < o->np; i++) if (o->props[i].key == key) return &o->props[i]; return NULL; }
    u32 m = o->cap * 2 - 1;
    for (u32 h = khash(key) & m; hs[h]; h = (h + 1) & m) if (o->props[hs[h] - 1].key == key) return &o->props[hs[h] - 1];
    return NULL;
}
Prop *find_own(RT *rt, JObj *o, JV key)
{
    if (o->h.b & OF_LAZY && (key == rt->atom[A_prototype] || key == rt->atom[A_name] || key == rt->atom[A_length])) materialize(rt, o);
    return raw_own(o, key);
}
Prop *add_prop(RT *rt, JObj *o, JV key, JV v, int fl)      /* key is not there yet */
{
    if (o->np >= o->cap) { if (o->live > (1u << 22)) mem_die(rt->m); rehash(rt, o, o->live < o->np / 2 && o->cap > 4 ? o->cap : o->cap ? o->cap * 2 : 4); }
    Prop *p = &o->props[o->np++];
    p->key = key; p->v = v; p->fl = (u32)fl;
    o->live++;
    if (o->hash) { u32 m = o->cap * 2 - 1, h = khash(key) & m; while (o->hash[h]) h = (h + 1) & m; o->hash[h] = (int)o->np; }
    return p;
}
void del_own(RT *rt, JObj *o, JV key)
{
    Prop *p = find_own(rt, o, key);
    if (!p) return;
    p->key = 0; p->v = UNDEF; o->live--;
    if (o->hash && o->live * 4 < o->np) rehash(rt, o, o->cap);
    else if (!o->hash) { u32 i = (u32)(p - o->props); memmove(p, p + 1, (size_t)(o->np - i - 1) * sizeof *p); o->np--; }
}
static void put(RT *rt, JObj *o, JV key, JV v, int fl) { Prop *p = raw_own(o, key); if (p) { p->v = v; p->fl = (u32)fl; } else add_prop(rt, o, key, v, fl); }
void def(RT *rt, JObj *o, const char *name, JV v, int fl) { put(rt, o, intern_c(rt, name), v, fl); }
void def_sym(RT *rt, JObj *o, int sym, JV v, int fl) { put(rt, o, rt->sym[sym], v, fl); }
JObj *new_fn(RT *rt, const char *name, NativeFn f, int argc, int magic)
{
    JObj *o = new_obj(rt, O_NATIVE, rt->proto[PR_FUNCTION]);
    union { NativeFn f; void *p; } u;
    u.f = f;
    o->u = u.p; o->u2 = (void *)(uintptr_t)name; o->v = mk_num(magic); o->alen = (u32)argc; o->h.b = OF_LAZY;      /* name must live forever */
    return o;
}
void def_fn(RT *rt, JObj *o, const char *name, NativeFn f, int argc, int magic) { def(rt, o, name, mk_obj(new_fn(rt, name, f, argc, magic)), PF_W | PF_C); }
JObj *new_pair(RT *rt, JV get, JV set) { JObj *p = new_array(rt, 2); p->arr[0] = get; p->arr[1] = set; p->alen = 2; return p; }
void def_acc(RT *rt, JObj *o, const char *name, NativeFn g, NativeFn s, int magic) { JV get = g ? mk_obj(new_fn(rt, name, g, 0, magic)) : UNDEF, set = s ? mk_obj(new_fn(rt, name, s, 1, magic)) : UNDEF; def(rt, o, name, mk_obj(new_pair(rt, get, set)), PF_E | PF_C | PF_ACC); }
static void materialize(RT *rt, JObj *o)                   /* name, length and prototype of a function: made when first asked for */
{
    o->h.b &= (u8)~OF_LAZY;
    JV name = rt->atom[A_empty];
    int len = 0, had = 0;
    if (CLS(o) == O_FUNC) {
        Fn *f = o->u;
        if (is_str(f->name)) name = f->name;
        else if (is_sym(f->name)) { JSym *s = PTR(f->name); name = s->desc ? mk_str(s->desc) : name; }
        len = f->nparam;
        if ((!(f->flags & (FN_ARROW | FN_METHOD)) && !(f->flags & FN_ASYNC && !(f->flags & FN_GEN))) && !raw_own(o, rt->atom[A_prototype])) {
            JObj *p = new_obj(rt, O_OBJECT, rt->proto[f->flags & FN_GEN ? f->flags & FN_ASYNC ? PR_ASYNCGEN : PR_GEN : PR_OBJECT]);
            if (!(f->flags & FN_GEN)) add_prop(rt, p, rt->atom[A_constructor], mk_obj(o), PF_W | PF_C);
            add_prop(rt, o, rt->atom[A_prototype], mk_obj(p), PF_W);
        }
    } else if (CLS(o) == O_NATIVE) { name = intern_c(rt, o->u2 ? (const char *)o->u2 : ""); len = (int)o->alen; }
    else had = 1;
    if (!raw_own(o, rt->atom[A_length])) add_prop(rt, o, rt->atom[A_length], mk_num(len), PF_C);
    if (!had && !raw_own(o, rt->atom[A_name])) add_prop(rt, o, rt->atom[A_name], name, PF_C);
}
int key_index(JV key, u32 *i)
{
    if (!is_str(key)) return 0;
    JStr *s = STR(key);
    if (!s->len || s->len > 10 || s->s[0] < '0' || s->s[0] > '9' || (s->s[0] == '0' && s->len > 1)) return 0;
    u64 v = 0;
    for (u32 k = 0; k < s->len; k++) { if (s->s[k] < '0' || s->s[k] > '9') return 0; v = v * 10 + s->s[k] - '0'; }
    if (v >= 0xFFFFFFFFull) return 0;
    *i = (u32)v;
    return 1;
}
JV idx_key(RT *rt, u32 i) { u16 b[12]; int n = 0, k; u16 t[12]; do { t[n++] = (u16)('0' + i % 10); i /= 10; } while (i); for (k = 0; k < n; k++) b[k] = t[n - 1 - k]; return intern_u16(rt, b, n); }
JV to_key(RT *rt, JV v)
{
    if (is_str(v)) return mk_str(intern(rt, STR(v)));
    if (is_sym(v)) return v;
    if (is_num(v)) { double d = num_of(v); if (d >= 0 && d < 4294967295.0 && d == (double)(u32)d) return idx_key(rt, (u32)d); }
    if (is_obj(v)) { v = to_prim(rt, v, 2); CHECK(v); if (is_sym(v)) return v; }
    v = to_str(rt, v);
    CHECK(v);
    return mk_str(intern(rt, STR(v)));
}
static int has_arr(const JObj *o) { return CLS(o) == O_ARRAY || CLS(o) == O_ARGS; }
static JV proxy_trap(RT *rt, JObj *o, int atom, JV *tr) { JV h = o->arr[1]; if (!is_obj(o->arr[0]) || !is_obj(h)) return TYPE_ERR("The proxy has been revoked"); *tr = get_key(rt, h, rt->atom[atom]); return *tr; }
/* the own property of an object, whatever its class */
int has_own(RT *rt, JObj *o, JV key, JV *v, int *fl)
{
    u32 i;
    if (has_arr(o)) {
        if (key == rt->atom[A_length] && CLS(o) == O_ARRAY) { *v = mk_num(o->alen); *fl = PF_W; return 1; }
        if (key_index(key, &i) && i < o->alen && i < o->acap && o->arr[i] != EMPTY) { *v = o->arr[i]; *fl = o->h.b & OF_FROZEN ? PF_E : PF_ALL; return 1; }
    } else if (CLS(o) == O_STRING) {
        JStr *s = flat(rt, STR(o->v));
        if (key == rt->atom[A_length]) { *v = mk_num(s->len); *fl = 0; return 1; }
        if (key_index(key, &i) && i < s->len) { *v = str_u16(rt, s->s + i, 1); *fl = PF_E; return 1; }
    } else if (CLS(o) == O_TYPED) { if (key_index(key, &i)) { *fl = PF_W | PF_E | PF_C; return typed_get(o, i, v); } }
    else if (CLS(o) == O_PROXY) {
        JV tr = UNDEF;
        if (is_exc(proxy_trap(rt, o, A_getOwnPropertyDescriptor, &tr))) return -1;
        if (!is_nullish(tr)) {
            JV a[2] = { o->arr[0], key }, d = js_call(rt, tr, o->arr[1], 2, a);
            if (is_exc(d)) return -1;
            if (!is_obj(d)) return 0;
            *v = get_c(rt, d, "value"); *fl = (to_bool(rt, get_c(rt, d, "enumerable")) ? PF_E : 0) | PF_C | PF_W;
            return is_exc(*v) ? -1 : 1;
        }
        return has_own(rt, OBJ(o->arr[0]), key, v, fl);
    } else if (CLS(o) >= O_NODE && host_get(rt, o, key, v)) { if (is_exc(*v)) return -1; *fl = PF_ALL; return 1; }
    Prop *p = find_own(rt, o, key);
    if (!p) return 0;
    *v = p->v; *fl = (int)p->fl;
    return 1;
}
JV get_from(RT *rt, JObj *o, JV key, JV self)
{
    for (int guard = 0; o && guard < 10000; o = o->proto, guard++) {
        int c = CLS(o);
        if (c != O_OBJECT && c != O_FUNC && c != O_NATIVE) {
            JV v;
            int fl;
            if (c == O_PROXY) {
                JV tr = UNDEF;
                CHECK(proxy_trap(rt, o, A_get, &tr));
                if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
                if (is_nullish(tr)) return get_from(rt, OBJ(o->arr[0]), key, self);
                JV a[3] = { o->arr[0], key, self };
                return js_call(rt, tr, o->arr[1], 3, a);
            }
            if (c == O_ARRAY || c == O_ARGS || c == O_STRING || c == O_TYPED || c >= O_NODE) {
                int r = has_own(rt, o, key, &v, &fl);
                if (r < 0) return EXC;
                if (!r) { u32 i; if (c == O_TYPED && key_index(key, &i)) return UNDEF; continue; }
                if (!(fl & PF_ACC)) return v;
                JV g = OBJ(v)->arr[0];
                return is_undef(g) ? UNDEF : js_call(rt, g, self, 0, NULL);
            }
        }
        Prop *p = find_own(rt, o, key);
        if (!p) continue;
        if (!(p->fl & PF_ACC)) return p->v;
        JV g = OBJ(p->v)->arr[0];
        return is_undef(g) ? UNDEF : js_call(rt, g, self, 0, NULL);
    }
    return UNDEF;
}
static const char *what(RT *rt, JV key, char *buf, int cap) { if (is_sym(key)) snprintf(buf, (size_t)cap, "a symbol"); else { char *s = to_u8(rt, key, NULL); snprintf(buf, (size_t)cap, "'%.80s'", s); wf(rt->m, s); } return buf; }
JV get_key(RT *rt, JV b, JV key)
{
    char t[100];
    if (is_obj(b)) return get_from(rt, OBJ(b), key, b);
    if (is_str(b)) {
        JStr *s = STR(b);
        u32 i;
        if (key == rt->atom[A_length]) return mk_num(s->len);
        if (key_index(key, &i)) { if (i >= s->len) return UNDEF; return str_u16(rt, flat(rt, s)->s + i, 1); }
        return get_from(rt, rt->proto[PR_STRING], key, b);
    }
    if (is_num(b)) return get_from(rt, rt->proto[PR_NUMBER], key, b);
    if (TAG(b) == T_BOOL) return get_from(rt, rt->proto[PR_BOOLEAN], key, b);
    if (is_sym(b)) return get_from(rt, rt->proto[PR_SYMBOL], key, b);
    return TYPE_ERR("Cannot read properties of %s (reading %s)", b == JNULL ? "null" : "undefined", what(rt, key, t, sizeof t));
}
JV get_c(RT *rt, JV b, const char *n) { return get_key(rt, b, intern_c(rt, n)); }
JV get_idx(RT *rt, JV b, u32 i)
{
    if (is_obj(b)) { JObj *o = OBJ(b); if (has_arr(o) && i < o->acap && i < o->alen && o->arr[i] != EMPTY) return o->arr[i]; if (CLS(o) == O_TYPED) { JV v; return typed_get(o, i, &v) ? v : UNDEF; } }
    else if (is_str(b)) { JStr *s = STR(b); return i < s->len ? str_u16(rt, flat(rt, s)->s + i, 1) : UNDEF; }
    return get_key(rt, b, idx_key(rt, i));
}
JV get_elem(RT *rt, JV b, JV k)
{
    if (is_num(k)) { double d = num_of(k); if (d >= 0 && d < 4294967295.0) { u32 i = (u32)d; if ((double)i == d) return get_idx(rt, b, i); } }
    if (is_nullish(b)) { char t[100]; if (is_obj(k)) return TYPE_ERR("Cannot read properties of %s", b == JNULL ? "null" : "undefined"); return TYPE_ERR("Cannot read properties of %s (reading %s)", b == JNULL ? "null" : "undefined", what(rt, k, t, sizeof t)); }
    k = to_key(rt, k);
    CHECK(k);
    return get_key(rt, b, k);
}
JV set_idx(RT *rt, JObj *o, u32 i, JV v)                    /* an element of a real array */
{
    if (o->h.b & (OF_FROZEN | OF_NOEXT) && (o->h.b & OF_FROZEN || i >= o->alen)) return TYPE_ERR("Cannot assign to a frozen array");
    if (i >= o->acap) { if (i >= (1u << 26) || (i > 1000000 && i / 8 > o->alen)) return RANGE_ERR("The array is too long"); arr_room(rt, o, i + 1); }
    if (i >= o->alen) { for (u32 k = o->alen; k < i; k++) o->arr[k] = EMPTY; o->alen = i + 1; }
    o->arr[i] = v;
    return UNDEF;
}
static JV set_len(RT *rt, JObj *o, JV v)
{
    int ok;
    double d = to_num(rt, v, &ok);
    if (!ok) return EXC;
    if (d < 0 || d != (double)(u32)d) return RANGE_ERR("Invalid array length");
    if (o->h.b & OF_FROZEN) return TYPE_ERR("Cannot assign to a frozen array");
    u32 n = (u32)d;
    for (u32 i = n; i < o->alen && i < o->acap; i++) o->arr[i] = EMPTY;
    o->alen = n;
    return UNDEF;
}
static JV fail_set(RT *rt, JV key, int strict) { char t[100]; if (!strict) return UNDEF; return TYPE_ERR("Cannot assign to read only property %s", what(rt, key, t, sizeof t)); }
JV set_key(RT *rt, JV b, JV key, JV v, int strict)
{
    u32 i;
    if (!is_obj(b)) { char t[100]; if (is_nullish(b)) return TYPE_ERR("Cannot set properties of %s (setting %s)", b == JNULL ? "null" : "undefined", what(rt, key, t, sizeof t)); return UNDEF; }
    JObj *o = OBJ(b);
    for (JObj *q = o; q; q = q->proto) {
        int c = CLS(q);
        if (c == O_PROXY) {
            JV tr = UNDEF;
            CHECK(proxy_trap(rt, q, A_set, &tr));
            if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
            if (is_nullish(tr)) return set_key(rt, q->arr[0], key, v, strict);
            JV a[4] = { q->arr[0], key, v, b }, r = js_call(rt, tr, q->arr[1], 4, a);
            CHECK(r);
            return to_bool(rt, r) ? UNDEF : fail_set(rt, key, strict);
        }
        if (q == o) {
            if (has_arr(o)) { if (key == rt->atom[A_length] && c == O_ARRAY) return set_len(rt, o, v); if (key_index(key, &i)) return set_idx(rt, o, i, v); }
            else if (c == O_TYPED && key_index(key, &i)) return typed_set(rt, o, i, v);
            else if (c >= O_NODE && host_set(rt, o, key, v)) return is_undef(rt->exc) ? UNDEF : EXC;
        }
        Prop *p = find_own(rt, q, key);
        if (!p) continue;
        if (p->fl & PF_ACC) { JV s = OBJ(p->v)->arr[1]; if (is_undef(s)) return fail_set(rt, key, strict); JV r = js_call(rt, s, b, 1, &v); return is_exc(r) ? EXC : UNDEF; }
        if (!(p->fl & PF_W)) return fail_set(rt, key, strict);
        if (q == o) { p->v = v; return UNDEF; }
        break;
    }
    if (o->h.b & OF_NOEXT) return fail_set(rt, key, strict);
    add_prop(rt, o, key, v, PF_ALL);
    return UNDEF;
}
JV set_elem(RT *rt, JV b, JV k, JV v, int strict)
{
    if (is_num(k) && is_obj(b)) { double d = num_of(k); JObj *o = OBJ(b); if (d >= 0 && d < 4294967295.0 && (double)(u32)d == d) { if (has_arr(o)) return set_idx(rt, o, (u32)d, v); if (CLS(o) == O_TYPED) return typed_set(rt, o, (u32)d, v); } }
    if (is_nullish(b)) return TYPE_ERR("Cannot set properties of %s", b == JNULL ? "null" : "undefined");
    k = to_key(rt, k);
    CHECK(k);
    return set_key(rt, b, k, v, strict);
}
int has_key(RT *rt, JObj *o, JV key)                        /* -1: an exception */
{
    for (int g = 0; o && g < 10000; o = o->proto, g++) {
        JV v; int fl;
        if (CLS(o) == O_PROXY) { JV tr = UNDEF; if (is_exc(proxy_trap(rt, o, A_has, &tr))) return -1; if (is_nullish(tr)) { o = OBJ(o->arr[0]); if (stack_ok(rt->m)) return has_key(rt, o, key); return 0; } JV a[2] = { o->arr[0], key }, r = js_call(rt, tr, o->arr[1], 2, a); if (is_exc(r)) return -1; return to_bool(rt, r); }
        if (CLS(o) >= O_NODE && host_has(rt, o, key)) return 1;
        int r = CLS(o) >= O_NODE ? find_own(rt, o, key) != NULL : has_own(rt, o, key, &v, &fl);
        if (r) return r;
    }
    return 0;
}
int define_own(RT *rt, JObj *o, JV key, JV v, int fl)
{
    u32 i;
    if (CLS(o) == O_PROXY) { JV tr = UNDEF; if (is_exc(proxy_trap(rt, o, A_defineProperty, &tr))) return 0; if (is_nullish(tr)) return define_own(rt, OBJ(o->arr[0]), key, v, fl); JObj *d = new_plain(rt); def(rt, d, "value", v, PF_ALL); def(rt, d, "writable", mk_bool(fl & PF_W), PF_ALL); def(rt, d, "enumerable", mk_bool(fl & PF_E), PF_ALL); def(rt, d, "configurable", mk_bool(fl & PF_C), PF_ALL); JV a[3] = { o->arr[0], key, mk_obj(d) }; return !is_exc(js_call(rt, tr, o->arr[1], 3, a)); }
    if (has_arr(o)) {
        if (key == rt->atom[A_length] && CLS(o) == O_ARRAY) return !is_exc(set_len(rt, o, v));
        if (key_index(key, &i)) { if (fl & PF_ACC) { TYPE_ERR("Accessors on array elements are not supported"); return 0; } return !is_exc(set_idx(rt, o, i, v)); }
    }
    if (CLS(o) == O_TYPED && key_index(key, &i)) return !is_exc(typed_set(rt, o, i, v));
    if (CLS(o) >= O_NODE && CLS(o) != O_NODE && CLS(o) != O_WINDOW && host_set(rt, o, key, v)) return is_undef(rt->exc);
    Prop *p = find_own(rt, o, key);
    if (p) {
        if (!(p->fl & PF_C) && !((p->fl & PF_W) && !(fl & PF_ACC) && !(p->fl & PF_ACC)) && !((p->fl & ~0u) == (u32)fl && strict_eq(rt, p->v, v))) { char t[100]; TYPE_ERR("Cannot redefine property %s", what(rt, key, t, sizeof t)); return 0; }
        p->v = v; p->fl = (u32)fl;
        return 1;
    }
    if (o->h.b & OF_NOEXT) { TYPE_ERR("Cannot add a property, the object is not extensible"); return 0; }
    add_prop(rt, o, key, v, fl);
    return 1;
}
int delete_key(RT *rt, JObj *o, JV key)                     /* 0: it stays, -1: an exception */
{
    u32 i;
    if (CLS(o) == O_PROXY) { JV tr = UNDEF; if (is_exc(proxy_trap(rt, o, A_deleteProperty, &tr))) return -1; if (is_nullish(tr)) return delete_key(rt, OBJ(o->arr[0]), key); JV a[2] = { o->arr[0], key }, r = js_call(rt, tr, o->arr[1], 2, a); return is_exc(r) ? -1 : to_bool(rt, r); }
    if (has_arr(o) && key_index(key, &i)) { if (o->h.b & OF_FROZEN) return 0; if (i < o->alen && i < o->acap) o->arr[i] = EMPTY; return 1; }
    if (CLS(o) >= O_NODE && host_del(rt, o, key)) return 1;
    Prop *p = find_own(rt, o, key);
    if (!p) return 1;
    if (!(p->fl & PF_C)) return 0;
    del_own(rt, o, key);
    return 1;
}
static int u32_cmp(const void *a, const void *b) { u32 x = *(const u32 *)a, y = *(const u32 *)b; return x < y ? -1 : x > y; }
JObj *own_keys(RT *rt, JObj *o, int fl)
{
    JObj *r = new_array(rt, 0);
    if (CLS(o) == O_PROXY) {
        JV tr = UNDEF;
        if (is_exc(proxy_trap(rt, o, A_ownKeys, &tr))) return NULL;
        if (is_nullish(tr)) return own_keys(rt, OBJ(o->arr[0]), fl);
        JV a = o->arr[0], l = js_call(rt, tr, o->arr[1], 1, &a);
        if (is_exc(l)) return NULL;
        if (!is_cls(l, O_ARRAY)) { TYPE_ERR("ownKeys must return an array"); return NULL; }
        for (u32 i = 0; i < OBJ(l)->alen; i++) { JV k = get_idx(rt, l, i), v; int f; if (!(is_str(k) ? fl & 1 : is_sym(k) && (fl & 2))) continue; k = to_key(rt, k); if (fl & 4) { int h = has_own(rt, o, k, &v, &f); if (h < 0) return NULL; if (!h || !(f & PF_E)) continue; } arr_push(rt, r, k); }
        return r;
    }
    if (fl & 1) {
        if (has_arr(o)) { for (u32 i = 0; i < o->alen && i < o->acap; i++) if (o->arr[i] != EMPTY) arr_push(rt, r, idx_key(rt, i)); }
        else if (CLS(o) == O_STRING) { for (u32 i = 0; i < STR(o->v)->len; i++) arr_push(rt, r, idx_key(rt, i)); }
        else if (CLS(o) == O_TYPED) { for (u32 i = 0; i < typed_len(o); i++) arr_push(rt, r, idx_key(rt, i)); }
        else if (CLS(o) >= O_NODE) host_keys(rt, o, r);
        if (!(fl & 4) && (CLS(o) == O_ARRAY || CLS(o) == O_STRING)) arr_push(rt, r, rt->atom[A_length]);
    }
    if (o->h.b & OF_LAZY && !(fl & 4)) materialize(rt, o);
    /* numbers first, in order */
    u32 *ix = NULL, v;
    int n = 0, cap = 0;
    if (fl & 1) for (u32 i = 0; i < o->np; i++) if (o->props[i].key && key_index(o->props[i].key, &v) && (!(fl & 4) || o->props[i].fl & PF_E)) { GROW(rt->m, ix, n, cap); ix[n++] = v; }
    if (n) { qsort(ix, (size_t)n, sizeof *ix, u32_cmp); for (int i = 0; i < n; i++) arr_push(rt, r, idx_key(rt, ix[i])); wf(rt->m, ix); }
    for (int pass = 0; pass < 2; pass++) for (u32 i = 0; i < o->np; i++) {
        JV k = o->props[i].key;
        if (!k || (fl & 4 && !(o->props[i].fl & PF_E))) continue;
        if (pass ? !(is_sym(k) && fl & 2) : !(is_str(k) && fl & 1)) continue;
        if (!pass && (key_index(k, &v) || (STR(k)->len && STR(k)->s[0] == '#' && !(o->props[i].fl & PF_E)))) continue;
        arr_push(rt, r, k);
    }
    return r;
}

/* ==== conversions ================================================================================= */
JV to_prim(RT *rt, JV v, int hint)
{
    if (!is_obj(v)) return v;
    JV f = get_key(rt, v, rt->sym[Y_toPrimitive]);
    CHECK(f);
    if (!is_nullish(f)) { JV h = str_c(rt, hint == 0 ? "default" : hint == 1 ? "number" : "string"), r = js_call(rt, f, v, 1, &h); CHECK(r); if (!is_obj(r)) return r; return TYPE_ERR("Cannot convert the object to a primitive value"); }
    for (int i = 0; i < 2; i++) {
        f = get_key(rt, v, rt->atom[(hint == 2) ^ i ? A_toString : A_valueOf]);
        CHECK(f);
        if (is_callable(f)) { JV r = js_call(rt, f, v, 0, NULL); CHECK(r); if (!is_obj(r)) return r; }
    }
    return TYPE_ERR("Cannot convert the object to a primitive value");
}
JV num_to_str(RT *rt, double d, int radix)
{
    char b[1200];
    if (d != d) return str_c(rt, "NaN");
    if (isinf(d)) return str_c(rt, d < 0 ? "-Infinity" : "Infinity");
    if (d == 0) return rt->small['0'];
    if (radix != 10) {
        static const char dg[] = "0123456789abcdefghijklmnopqrstuvwxyz";
        double a = fabs(d), ip = floor(a), fp = a - ip;
        char t[1100];
        int n = 0, k = 0;
        if (d < 0) b[k++] = '-';
        do { double q = floor(ip / radix); t[n++] = dg[(int)(ip - q * radix)]; ip = q; } while (ip > 0 && n < 1080);
        while (n) b[k++] = t[--n];
        if (fp > 0) { b[k++] = '.'; double eps = a * 1.1e-16; for (int i = 0; i < 52 && fp > eps; i++) { fp *= radix; eps *= radix; int x = (int)fp; b[k++] = dg[x]; fp -= x; } }
        b[k] = 0;
        return str_c(rt, b);
    }
    if (d == floor(d) && fabs(d) < 1e15) { snprintf(b, sizeof b, "%lld", (long long)d); return str_c(rt, b); }
    char t[40];
    int p = 15;
    for (; p <= 17; p++) { snprintf(t, sizeof t, "%.*e", p - 1, d); if (strtod(t, NULL) == d) break; }      /* the shortest that reads back the same */
    if (p == 15) for (int q = 1; q < 15; q++) { char u[40]; snprintf(u, sizeof u, "%.*e", q - 1, d); if (strtod(u, NULL) == d) { memcpy(t, u, sizeof t); break; } }
    char dig[24];
    int nd = 0, k = 0, i = 0;
    if (t[0] == '-') { b[k++] = '-'; i = 1; }
    for (; t[i] && t[i] != 'e'; i++) if (t[i] != '.' && nd < 20) dig[nd++] = t[i];
    int e = t[i] == 'e' ? atoi(t + i + 1) : 0;
    while (nd > 1 && dig[nd - 1] == '0') nd--;
    if (e >= 0 && e < 21) { for (i = 0; i <= e || i < nd; i++) { if (i == e + 1) b[k++] = '.'; b[k++] = i < nd ? dig[i] : '0'; } }
    else if (e < 0 && e >= -6) { b[k++] = '0'; b[k++] = '.'; for (i = -1; i > e; i--) b[k++] = '0'; for (i = 0; i < nd; i++) b[k++] = dig[i]; }
    else { b[k++] = dig[0]; if (nd > 1) { b[k++] = '.'; for (i = 1; i < nd; i++) b[k++] = dig[i]; } k += snprintf(b + k, 10, "e%c%d", e < 0 ? '-' : '+', abs(e)); }
    b[k] = 0;
    return str_c(rt, b);
}
JV to_str(RT *rt, JV v)
{
    if (is_str(v)) return v;
    if (is_num(v)) { double d = num_of(v); if (d >= 0 && d < 10 && d == (int)d) return rt->small['0' + (int)d]; return num_to_str(rt, d, 10); }
    switch (TAG(v)) { case T_UNDEF: return rt->atom[A_undefined]; case T_NULL: return intern_c(rt, "null"); case T_BOOL: return intern_c(rt, v == JTRUE ? "true" : "false"); case T_SYM: return TYPE_ERR("Cannot convert a symbol to a string"); }
    if (!is_obj(v)) return rt->atom[A_undefined];
    v = to_prim(rt, v, 2);
    CHECK(v);
    return to_str(rt, v);
}
static int ws16(int c) { return c == ' ' || (c >= 9 && c <= 13) || c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000; }
double str_to_num(RT *rt, JStr *s)
{
    s = flat(rt, s);
    u32 a = 0, z = s->len;
    char b[512];
    while (a < z && ws16(s->s[a])) a++;
    while (z > a && ws16(s->s[z - 1])) z--;
    if (a == z) return 0;
    if (z - a > 2 && s->s[a] == '0' && strchr("xXoObB", s->s[a + 1] < 128 ? s->s[a + 1] : 1)) {
        int rad = (s->s[a + 1] | 32) == 'x' ? 16 : (s->s[a + 1] | 32) == 'o' ? 8 : 2;
        double v = 0;
        for (u32 i = a + 2; i < z; i++) { int c = s->s[i], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : 99; if (d >= rad) return NAN; v = v * rad + d; }
        return v;
    }
    u32 n = 0;
    int dig = 0, ex = 0;
    for (u32 i = a; i < z; i++) { int c = s->s[i]; if (c >= '0' && c <= '9') dig = 1; else if ((c == 'e' || c == 'E') && dig && !ex) ex = 1; else if (c != '+' && c != '-' && c != '.') { n = 0; dig = 0; break; } if (n < sizeof b - 1) b[n++] = (char)c; }
    if (!dig) { u32 q = a + (s->s[a] == '+' || s->s[a] == '-'); static const char inf[] = "Infinity"; if (z - q == 8) { u32 k = 0; while (k < 8 && s->s[q + k] == inf[k]) k++; if (k == 8) return s->s[a] == '-' ? -INFINITY : INFINITY; } return NAN; }
    b[n] = 0;
    char *e;
    double v = strtod(b, &e);
    return *e || (e > b && (e[-1] == 'e' || e[-1] == 'E')) ? NAN : v;
}
double to_num(RT *rt, JV v, int *ok)
{
    *ok = 1;
    if (is_num(v)) return num_of(v);
    switch (TAG(v)) { case T_UNDEF: return NAN; case T_NULL: return 0; case T_BOOL: return v == JTRUE; case T_STR: return str_to_num(rt, STR(v)); case T_SYM: TYPE_ERR("Cannot convert a symbol to a number"); *ok = 0; return NAN; }
    if (!is_obj(v)) return NAN;
    v = to_prim(rt, v, 1);
    if (is_exc(v)) { *ok = 0; return NAN; }
    return to_num(rt, v, ok);
}
double to_int(RT *rt, JV v, int *ok) { double d = to_num(rt, v, ok); return d != d ? 0 : trunc(d); }
s32 to_i32(double d) { if (d != d || isinf(d)) return 0; if (fabs(d) < 2147483648.0) return (s32)d; d = fmod(trunc(d), 4294967296.0); if (d < 0) d += 4294967296.0; return (s32)(u32)d; }
int to_bool(RT *rt, JV v) { (void)rt; if (is_num(v)) { double d = num_of(v); return d == d && d != 0; } switch (TAG(v)) { case T_BOOL: return v == JTRUE; case T_STR: return STR(v)->len > 0; case T_OBJ: case T_SYM: return 1; } return 0; }
JObj *to_obj(RT *rt, JV v)
{
    if (is_obj(v)) return OBJ(v);
    if (is_nullish(v) || TAG(v) == T_INT) { TYPE_ERR("Cannot convert undefined or null to object"); return NULL; }
    int c = is_str(v) ? O_STRING : is_num(v) ? O_NUM : is_sym(v) ? O_SYMBOL : O_BOOL;
    JObj *o = new_obj(rt, c, rt->proto[c == O_STRING ? PR_STRING : c == O_NUM ? PR_NUMBER : c == O_SYMBOL ? PR_SYMBOL : PR_BOOLEAN]);
    o->v = v;
    return o;
}
int strict_eq(RT *rt, JV a, JV b)
{
    if (is_num(a) && is_num(b)) return num_of(a) == num_of(b);
    if (is_str(a) && is_str(b)) return str_eq(rt, STR(a), STR(b));
    return a == b;
}
int same_value0(RT *rt, JV a, JV b) { if (is_num(a) && is_num(b) && num_of(a) != num_of(a) && num_of(b) != num_of(b)) return 1; return strict_eq(rt, a, b); }
JV loose_eq(RT *rt, JV a, JV b)
{
    for (int g = 0; g < 8; g++) {
        if ((is_num(a) && is_num(b)) || TAG(a) == TAG(b)) return mk_bool(strict_eq(rt, a, b));
        if (is_nullish(a) || is_nullish(b)) return mk_bool(is_nullish(a) && is_nullish(b));
        if (is_obj(a) && !is_obj(b)) { a = to_prim(rt, a, 0); CHECK(a); continue; }
        if (is_obj(b) && !is_obj(a)) { b = to_prim(rt, b, 0); CHECK(b); continue; }
        if (is_sym(a) || is_sym(b)) return JFALSE;
        int ok;
        return mk_bool(to_num(rt, a, &ok) == to_num(rt, b, &ok));
    }
    return JFALSE;
}
JV js_typeof(RT *rt, JV v)
{
    if (is_num(v)) return rt->atom[A_number];
    switch (TAG(v)) { case T_UNDEF: return rt->atom[A_undefined]; case T_BOOL: return rt->atom[A_boolean]; case T_STR: return rt->atom[A_string]; case T_SYM: return rt->atom[A_symbol]; case T_OBJ: return rt->atom[is_callable(v) ? A_function : A_object]; }
    return rt->atom[A_object];
}
JV js_add(RT *rt, JV a, JV b)
{
    if (is_num(a) && is_num(b)) return mk_num(num_of(a) + num_of(b));
    if (is_str(a) && is_str(b)) return str_cat(rt, a, b);
    a = to_prim(rt, a, 0); CHECK(a);
    b = to_prim(rt, b, 0); CHECK(b);
    if (is_str(a) || is_str(b)) { a = to_str(rt, a); CHECK(a); b = to_str(rt, b); CHECK(b); return str_cat(rt, a, b); }
    int ok;
    double x = to_num(rt, a, &ok);
    if (!ok) return EXC;
    double y = to_num(rt, b, &ok);
    return ok ? mk_num(x + y) : EXC;
}
JV instance_of(RT *rt, JV v, JV c)
{
    if (!is_obj(c)) return TYPE_ERR("The right side of instanceof is not a function");
    JV h = get_key(rt, c, rt->sym[Y_hasInstance]);
    CHECK(h);
    if (!is_nullish(h)) { JV r = js_call(rt, h, c, 1, &v); CHECK(r); return mk_bool(to_bool(rt, r)); }
    if (!is_callable(c)) return TYPE_ERR("The right side of instanceof is not a function");
    if (CLS(OBJ(c)) == O_BOUND) return instance_of(rt, v, OBJ(c)->arr[0]);
    if (!is_obj(v)) return JFALSE;
    JV p = get_key(rt, c, rt->atom[A_prototype]);
    CHECK(p);
    if (!is_obj(p)) return TYPE_ERR("The function has no prototype object");
    for (JObj *o = OBJ(v)->proto; o; o = o->proto) if (o == OBJ(p)) return JTRUE;
    return JFALSE;
}
JObj *proto_for(RT *rt, JV newt, int dflt) { if (is_obj(newt)) { JV p = get_key(rt, newt, rt->atom[A_prototype]); if (is_obj(p)) return OBJ(p); if (is_exc(p)) rt->exc = UNDEF; } return rt->proto[dflt]; }
JV iter_result(RT *rt, JV v, int done) { JObj *o = new_plain(rt); rehash(rt, o, 4); add_prop(rt, o, rt->atom[A_value], v, PF_ALL); add_prop(rt, o, rt->atom[A_done], mk_bool(done), PF_ALL); return mk_obj(o); }

/* ==== calls ========================================================================================== */
static JV run(RT *rt, Frame *f);
static Env *env_new(RT *rt, int n, Env *up) { Env *e = cell(rt, C_ENV); e->up = up; e->h.x = (u32)n; e->v = n <= 4 ? e->in : wan(rt->m, (size_t)n, sizeof(JV)); for (int i = 0; i < n; i++) e->v[i] = EMPTY; return e; }
static void prologue(RT *rt, Frame *f, Fn *fn, JObj *callee, JV self, JV newt, int argc, JV *argv, JV *r)
{
    memset(f, 0, sizeof *f);
    f->fn = fn; f->callee = callee; f->newt = newt; f->res = UNDEF; f->argc = argc; f->argv = argv; f->r = r;
    if (fn->flags & FN_ARROW) self = callee->v;
    else if (!(fn->flags & FN_STRICT)) { if (is_nullish(self)) self = mk_obj(rt->global); else if (!is_obj(self) && self != EMPTY) { JObj *o = to_obj(rt, self); self = o ? mk_obj(o) : self; } }
    f->self = self;
    int np = 0;
    for (; np < argc && np < fn->nargs; np++) r[np] = argv[np];
    for (int i = np; i < fn->nloc; i++) r[i] = UNDEF;
    f->env = callee ? callee->u2 : NULL;
    if (fn->env0) f->env = env_new(rt, fn->env0, f->env);
    if (fn->arg_slot >= 0) { JObj *a = new_obj(rt, O_ARGS, rt->proto[PR_OBJECT]); arr_room(rt, a, (u32)argc); for (int i = 0; i < argc; i++) a->arr[i] = argv[i]; a->alen = (u32)argc; add_prop(rt, a, rt->atom[A_length], mk_num(argc), PF_W | PF_C); add_prop(rt, a, rt->sym[Y_iterator], get_key(rt, mk_obj(rt->proto[PR_ARRAY]), rt->sym[Y_iterator]), PF_W | PF_C); r[fn->arg_slot] = mk_obj(a); }
    if (fn->self_slot >= 0) r[fn->self_slot] = mk_obj(callee);
    f->sp = fn->nloc;
}
static JV call_closure(RT *rt, JObj *o, JV self, JV newt, int argc, JV *argv)
{
    Fn *fn = o->u;
    if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
    if (fn->flags & (FN_ASYNC | FN_GEN)) {
        JObj *g = new_obj(rt, O_GEN, rt->proto[(fn->flags & (FN_ASYNC | FN_GEN)) == (FN_ASYNC | FN_GEN) ? PR_ASYNCGEN : PR_GEN]);
        Gen *q = wa(rt->m, sizeof *q);
        q->f.self = q->f.newt = q->f.res = q->send = q->ret = UNDEF;
        g->u = q;
        q->args = wan(rt->m, (size_t)argc + 1, sizeof(JV));
        for (int i = 0; i < argc; i++) q->args[i] = argv[i];
        q->f.argc = argc;
        q->nregs = fn->nloc + fn->maxsp + 4;
        q->regs = wan(rt->m, (size_t)q->nregs, sizeof(JV));
        prologue(rt, &q->f, fn, o, self, newt, argc, q->args, q->regs);
        if (fn->flags & FN_GEN) { JV p = get_key(rt, mk_obj(o), rt->atom[A_prototype]); if (is_obj(p)) g->proto = OBJ(p); return mk_obj(g); }
        q->promise = promise_new(rt);
        g->proto = NULL;
        js_await(rt, g, EMPTY);                            /* runs up to the first await */
        return is_exc(rt->killed ? EXC : UNDEF) ? EXC : mk_obj(q->promise);
    }
    int need = fn->nloc + fn->maxsp + 4;
    if (rt->stkat + need > rt->stkcap) return RANGE_ERR("Too much recursion");
    Frame f;
    int at = rt->stkat;
    rt->stkat += need;
    prologue(rt, &f, fn, o, self, newt, argc, argv, rt->stk + at);
    f.prev = rt->top; rt->top = &f;
    JV v = run(rt, &f);
    rt->top = f.prev;
    rt->stkat = at;
    if (is_obj(newt) && fn->flags & FN_CTOR && !is_exc(v) && !is_obj(v)) {
        if (f.self == EMPTY) return throw_err(rt, PR_REFERENCEERROR, "super() was not called in the constructor");
        return f.self;
    }
    return v;
}
JV js_call(RT *rt, JV fv, JV self, int argc, JV *argv)
{
    if (!is_obj(fv)) return TYPE_ERR("Not a function");
    JObj *o = OBJ(fv);
    if (--rt->ticks < 0 && js_poll(rt)) return EXC;
    switch (CLS(o)) {
    case O_NATIVE: { union { NativeFn f; void *p; } u; u.p = o->u; if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion"); rt->newt = UNDEF; return u.f(rt, self, argc, argv, (int)num_of(o->v)); }
    case O_FUNC: if (((Fn *)o->u)->flags & FN_CLASS) return TYPE_ERR("A class constructor needs new"); return call_closure(rt, o, self, UNDEF, argc, argv);
    case O_BOUND: {
        int nb = (int)o->alen - 2;
        JObj *all = new_array(rt, nb + argc + 1);
        for (int i = 0; i < nb; i++) arr_push(rt, all, o->arr[i + 2]);
        for (int i = 0; i < argc; i++) arr_push(rt, all, argv[i]);
        if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
        JV r = js_call(rt, o->arr[0], o->arr[1], nb + argc, all->arr);
        KEEP(all);
        return r;
    }
    case O_PROXY: {
        JV tr = UNDEF;
        CHECK(proxy_trap(rt, o, A_apply, &tr));
        if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
        if (is_nullish(tr)) return js_call(rt, o->arr[0], self, argc, argv);
        JObj *l = new_array(rt, argc);
        for (int i = 0; i < argc; i++) arr_push(rt, l, argv[i]);
        JV a[3] = { o->arr[0], self, mk_obj(l) }, r = js_call(rt, tr, o->arr[1], 3, a);
        KEEP(l);
        return r;
    }
    }
    return TYPE_ERR("Not a function");
}
static JV init_fields(RT *rt, JObj *ctor, JV self) { Prop *p = raw_own(ctor, rt->sym[Y_isConcat]); if (!p) return UNDEF; return call_closure(rt, OBJ(p->v), self, UNDEF, 0, NULL); }      /* (the fields function is kept under a symbol no program has on its class) */
JV js_new(RT *rt, JV fv, int argc, JV *argv, JV newt)
{
    if (!is_obj(fv)) return TYPE_ERR("Not a constructor");
    JObj *o = OBJ(fv);
    if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
    if (CLS(o) == O_NATIVE && o->h.b & OF_CTOR) { union { NativeFn f; void *p; } u; u.p = o->u; rt->newt = newt; return u.f(rt, UNDEF, argc, argv, (int)num_of(o->v)); }
    if (CLS(o) == O_BOUND) { int nb = (int)o->alen - 2; JObj *all = new_array(rt, nb + argc + 1); for (int i = 0; i < nb; i++) arr_push(rt, all, o->arr[i + 2]); for (int i = 0; i < argc; i++) arr_push(rt, all, argv[i]); JV r = js_new(rt, o->arr[0], nb + argc, all->arr, newt == fv ? o->arr[0] : newt); KEEP(all); return r; }
    if (CLS(o) == O_PROXY) { JV tr = UNDEF; CHECK(proxy_trap(rt, o, A_construct, &tr)); if (is_nullish(tr)) return js_new(rt, o->arr[0], argc, argv, newt == fv ? o->arr[0] : newt); JObj *l = new_array(rt, argc); for (int i = 0; i < argc; i++) arr_push(rt, l, argv[i]); JV a[3] = { o->arr[0], mk_obj(l), newt }; return js_call(rt, tr, o->arr[1], 3, a); }
    if (CLS(o) != O_FUNC) return TYPE_ERR("Not a constructor");
    Fn *fn = o->u;
    if (fn->flags & (FN_ARROW | FN_ASYNC | FN_GEN) || (fn->flags & FN_METHOD && !(fn->flags & FN_CTOR))) return TYPE_ERR("Not a constructor");
    if (fn->flags & FN_DERIVED) return call_closure(rt, o, EMPTY, newt, argc, argv);
    JV self = mk_obj(new_obj(rt, O_OBJECT, proto_for(rt, newt, PR_OBJECT)));
    CHECK(init_fields(rt, o, self));
    JV r = call_closure(rt, o, self, newt, argc, argv);
    return is_exc(r) || is_obj(r) ? r : self;
}

/* ---- iteration ---- */
JV js_get_iter(RT *rt, JV v, JV *next)
{
    if (is_nullish(v)) return TYPE_ERR("%s is not iterable", v == JNULL ? "null" : "undefined");
    JV f = get_key(rt, v, rt->sym[Y_iterator]);
    CHECK(f);
    if (!is_callable(f)) return TYPE_ERR("The value is not iterable");
    JV it = js_call(rt, f, v, 0, NULL);
    CHECK(it);
    if (!is_obj(it)) return TYPE_ERR("The iterator is not an object");
    *next = get_key(rt, it, rt->atom[A_next]);
    CHECK(*next);
    return it;
}
JV js_iter_next(RT *rt, JV it, JV next, int *done)
{
    JV r = js_call(rt, next, it, 0, NULL);
    *done = 1;
    CHECK(r);
    if (!is_obj(r)) return TYPE_ERR("The iterator result is not an object");
    JV d = get_key(rt, r, rt->atom[A_done]);
    CHECK(d);
    if (to_bool(rt, d)) return UNDEF;
    *done = 0;
    return get_key(rt, r, rt->atom[A_value]);
}
void js_iter_close(RT *rt, JV it)
{
    JV keep = rt->exc;
    if (!is_obj(it) || rt->killed) return;
    JV f = get_key(rt, it, rt->atom[A_return_]);
    if (is_callable(f)) js_call(rt, f, it, 0, NULL);
    if (!rt->killed) rt->exc = keep;
}
/* arrays whose iterator nobody has touched need none */
static int plain_array(RT *rt, JV v)
{
    if (!is_cls(v, O_ARRAY) || OBJ(v)->proto != rt->proto[PR_ARRAY] || OBJ(v)->np) return 0;
    Prop *p = raw_own(rt->proto[PR_ARRAY], rt->sym[Y_iterator]), *q = raw_own(rt->proto[PR_ARRITER], rt->atom[A_next]);
    return p && q && is_cls(p->v, O_NATIVE) && is_cls(q->v, O_NATIVE);
}
static JV spread(RT *rt, JObj *to, JV v)
{
    if (plain_array(rt, v)) { JObj *a = OBJ(v); for (u32 i = 0; i < a->alen; i++) CHECK(arr_push(rt, to, i < a->acap && a->arr[i] != EMPTY ? a->arr[i] : UNDEF)); return UNDEF; }
    JV next, it = js_get_iter(rt, v, &next);
    CHECK(it);
    for (int done;;) { JV x = js_iter_next(rt, it, next, &done); CHECK(x); if (done) return UNDEF; CHECK(arr_push(rt, to, x)); }
}

/* ---- generators and async functions: the frame is on the heap ---- */
JV gen_resume(RT *rt, JObj *g, JV v, int mode)             /* mode 0 next, 1 throw, 2 return; the value it stops with (q->state says why) */
{
    Gen *q = g->u;
    if (q->state == 2) return TYPE_ERR("The generator is already running");
    if (q->state == 3 || (q->state == 0 && mode)) { q->state = 3; return mode == 1 ? js_throw(rt, v) : mode == 2 ? v : UNDEF; }
    if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
    q->send = v; q->mode = q->state == 0 ? 0 : mode + 1;   /* 0: the first start */
    q->state = 2;
    q->f.gen = 1; q->f.done = 1;
    q->f.prev = rt->top; rt->top = &q->f;
    q->f.argv = q->args;
    JV keep = mk_obj(g);
    JV r = run(rt, &q->f);
    rt->top = q->f.prev;
    q->f.prev = NULL;
    q->state = q->f.done ? 3 : 1;
    (void)*(volatile JV *)&keep;
    return r;
}

int gen_awaits(JObj *g) { Gen *q = g->u; return q->state == 1 && q->f.pc > 0 && q->f.fn->code[q->f.pc - 1] == OP_AWAIT; }

/* ==== the interpreter ==================================================================================== */
static JV not_fn(RT *rt, Frame *f, int pc)                  /* "x is not a function", with a name if the code before tells one */
{
    Fn *fn = f->fn;
    char t[100];
    (void)pc;
    int best = -1;
    /* the last GETPROP2 / GETGLOBAL before this call that is not deeper than it: a good guess is enough */
    for (int i = 0; i < pc; ) {
        int o = fn->code[i];
        if (o < 0 || o >= OP_COUNT) break;
        static const u8 len[OP_COUNT] = { [OP_CONST] = 1, [OP_GETLOC] = 1, [OP_SETLOC] = 1, [OP_INITLOC] = 1, [OP_GETLOCC] = 2, [OP_SETLOCC] = 2, [OP_GETENV] = 2, [OP_SETENV] = 2, [OP_INITENV] = 2, [OP_GETENVC] = 3, [OP_SETENVC] = 3, [OP_GETGLOBAL] = 1, [OP_SETGLOBAL] = 1, [OP_TYPEOFGLOBAL] = 1, [OP_DEFVAR] = 1, [OP_DEFLEX] = 1, [OP_INITLEX] = 1, [OP_PUSHENV] = 1, [OP_GETPROP] = 1, [OP_SETPROP] = 1, [OP_GETPROP2] = 1, [OP_DELPROP] = 1, [OP_CALL] = 1, [OP_NEW] = 1, [OP_JMP] = 1, [OP_JF] = 1, [OP_JT] = 1, [OP_JFK] = 1, [OP_JTK] = 1, [OP_JNNK] = 1, [OP_JNULLISH] = 1, [OP_JNUNDEF] = 1, [OP_DEFPROP] = 1, [OP_DEFGET] = 1, [OP_DEFSET] = 1, [OP_DEFMETHOD] = 1, [OP_OBJREST] = 1, [OP_CLOSURE] = 1, [OP_FORINNEXT] = 1, [OP_ITER] = 1, [OP_ITERNEXT] = 1, [OP_ITERUNWRAP] = 1, [OP_RET] = 1, [OP_GOSUB] = 1, [OP_GETSUPER] = 1, [OP_SETSUPER] = 1, [OP_REGEX] = 2, [OP_SAVEENV] = 1, [OP_LOADENV] = 1, [OP_THROWCONST] = 1, [OP_ARGREST] = 1 };
        if (o == OP_GETPROP2 || o == OP_GETGLOBAL || (o == OP_GETENVC)) best = i;
        i += 1 + len[o];
    }
    if (best >= 0) return TYPE_ERR("%s is not a function", what(rt, fn->k[fn->code[best + (fn->code[best] == OP_GETENVC ? 3 : 1)]], t, sizeof t));
    return TYPE_ERR("The value is not a function");
}
static JV global_get(RT *rt, JV key, int soft)
{
    Prop *p = raw_own(rt->lex, key);
    if (p) { if (p->v == EMPTY) { char t[100]; return throw_err(rt, PR_REFERENCEERROR, "Cannot access %s before initialization", what(rt, key, t, sizeof t)); } return p->v; }
    p = raw_own(rt->global, key);
    if (p && !(p->fl & PF_ACC)) return p->v;
    JV v = get_from(rt, rt->global, key, mk_obj(rt->global));
    if (is_undef(v) && !soft && has_key(rt, rt->global, key) <= 0) { char t[100]; return throw_err(rt, PR_REFERENCEERROR, "%s is not defined", what(rt, key, t, sizeof t)); }
    return v;
}
static void set_home(JObj *f, JObj *home) { if (CLS(f) == O_FUNC) f->arr = (JV *)(void *)home; }
static JObj *super_of(Frame *f) { JObj *h = f->callee ? (JObj *)(void *)f->callee->arr : NULL; return h ? h->proto : NULL; }
#define NUM2(OPR, NAME) { JV b = r[sp - 1], a = r[sp - 2]; if (is_num(a) && is_num(b)) { double x = num_of(a), y = num_of(b); r[--sp - 1] = OPR; break; } double x, y; int ok; x = to_num(rt, a, &ok); if (!ok) goto exc; y = to_num(rt, b, &ok); if (!ok) goto exc; r[--sp - 1] = OPR; break; }
#define INT2(OPR) { int ok; JV b = r[sp - 1], a = r[sp - 2]; double dx = to_num(rt, a, &ok); if (!ok) goto exc; double dy = to_num(rt, b, &ok); if (!ok) goto exc; s32 x = to_i32(dx), y = to_i32(dy); (void)x; (void)y; r[--sp - 1] = mk_num(OPR); break; }
#define CMP(OPR, SOP) { JV b = r[sp - 1], a = r[sp - 2]; if (is_num(a) && is_num(b)) { r[--sp - 1] = mk_bool(num_of(a) OPR num_of(b)); break; } a = to_prim(rt, a, 1); if (is_exc(a)) goto exc; b = to_prim(rt, b, 1); if (is_exc(b)) goto exc; if (is_str(a) && is_str(b)) { r[--sp - 1] = mk_bool(str_cmp(rt, STR(a), STR(b)) SOP 0); break; } int ok; double x = to_num(rt, a, &ok); if (!ok) goto exc; double y = to_num(rt, b, &ok); if (!ok) goto exc; r[--sp - 1] = mk_bool(x OPR y); break; }
#define TRY(v) do { JV t_ = (v); if (is_exc(t_)) goto exc; } while (0)
static JV run(RT *rt, Frame *f)
{
    Fn *fn = f->fn;
    const int *code = fn->code;
    JV *k = fn->k, *r = f->r, v;
    int pc = f->pc, sp = f->sp, strict = fn->flags & FN_STRICT;
    f->pc = pc;
    if (f->gen) {
        Gen *g = (Gen *)(void *)f;
        if (g->mode == 1) r[sp - 1] = g->send;             /* the value of yield or await */
        else if (g->mode == 2) { rt->exc = g->send; goto exc; }
        else if (g->mode == 3) {                           /* return(): the finally blocks run. Only the plain case: the nearest one */
            f->done = 1; g->ret = g->send;
            for (int i = 0; i < fn->nh; i++) if (pc > fn->h[i].from && pc <= fn->h[i].to && code[fn->h[i].at] == OP_LOADENV && code[fn->h[i].at + 2] == OP_INITLOC && code[fn->h[i].at + 4] == OP_GOSUB) {
                /* the handler of a finally: run it as if an exception went through, then return */
                rt->exc = MK(T_INT, 2); goto exc;
            }
            return g->send;
        }
    }
    for (;;) {
        int o = code[pc++];
        switch (o) {
        case OP_CONST: r[sp++] = k[code[pc++]]; break;
        case OP_UNDEF: r[sp++] = UNDEF; break;
        case OP_NUL: r[sp++] = JNULL; break;
        case OP_TRU: r[sp++] = JTRUE; break;
        case OP_FAL: r[sp++] = JFALSE; break;
        case OP_EMPTY: r[sp++] = EMPTY; break;
        case OP_POP: sp--; break;
        case OP_DUP: r[sp] = r[sp - 1]; sp++; break;
        case OP_DUP2: r[sp] = r[sp - 2]; r[sp + 1] = r[sp - 1]; sp += 2; break;
        case OP_SWAP: v = r[sp - 1]; r[sp - 1] = r[sp - 2]; r[sp - 2] = v; break;
        case OP_ROT3: v = r[sp - 1]; r[sp - 1] = r[sp - 2]; r[sp - 2] = r[sp - 3]; r[sp - 3] = v; break;
        case OP_ROT4: v = r[sp - 1]; r[sp - 1] = r[sp - 2]; r[sp - 2] = r[sp - 3]; r[sp - 3] = r[sp - 4]; r[sp - 4] = v; break;
        case OP_GETLOC: r[sp++] = r[code[pc++]]; break;
        case OP_SETLOC: r[code[pc++]] = r[sp - 1]; break;
        case OP_INITLOC: r[code[pc++]] = r[--sp]; break;
        case OP_GETLOCC: v = r[code[pc]]; if (v == EMPTY) goto tdz1; r[sp++] = v; pc += 2; break;
        case OP_SETLOCC: if (r[code[pc]] == EMPTY) goto tdz1; r[code[pc]] = r[sp - 1]; pc += 2; break;
        tdz1: { char t[100]; f->pc = pc; throw_err(rt, PR_REFERENCEERROR, "Cannot access %s before initialization", what(rt, k[code[pc + 1]], t, sizeof t)); goto exc; }
        case OP_GETENV: { Env *e = f->env; for (int d = code[pc]; d; d--) e = e->up; r[sp++] = e->v[code[pc + 1]]; pc += 2; break; }
        case OP_SETENV: { Env *e = f->env; for (int d = code[pc]; d; d--) e = e->up; e->v[code[pc + 1]] = r[sp - 1]; pc += 2; break; }
        case OP_INITENV: { Env *e = f->env; for (int d = code[pc]; d; d--) e = e->up; e->v[code[pc + 1]] = r[--sp]; pc += 2; break; }
        case OP_GETENVC: { Env *e = f->env; for (int d = code[pc]; d; d--) e = e->up; v = e->v[code[pc + 1]]; if (v == EMPTY) goto tdz2; r[sp++] = v; pc += 3; break; }
        case OP_SETENVC: { Env *e = f->env; for (int d = code[pc]; d; d--) e = e->up; if (e->v[code[pc + 1]] == EMPTY) goto tdz2; e->v[code[pc + 1]] = r[sp - 1]; pc += 3; break; }
        tdz2: { char t[100]; f->pc = pc; throw_err(rt, PR_REFERENCEERROR, "Cannot access %s before initialization", what(rt, k[code[pc + 2]], t, sizeof t)); goto exc; }
        case OP_GETGLOBAL: f->pc = pc; TRY(v = global_get(rt, k[code[pc++]], 0)); r[sp++] = v; break;
        case OP_TYPEOFGLOBAL: f->pc = pc; TRY(v = global_get(rt, k[code[pc++]], 1)); r[sp++] = js_typeof(rt, v); break;
        case OP_SETGLOBAL: {
            JV key = k[code[pc]];
            f->pc = pc++;
            Prop *p = raw_own(rt->lex, key);
            if (p) { if (p->v == EMPTY) { char t[100]; throw_err(rt, PR_REFERENCEERROR, "Cannot access %s before initialization", what(rt, key, t, sizeof t)); goto exc; } p->v = r[sp - 1]; break; }
            if (strict && has_key(rt, rt->global, key) <= 0) { char t[100]; throw_err(rt, PR_REFERENCEERROR, "%s is not defined", what(rt, key, t, sizeof t)); goto exc; }
            TRY(set_key(rt, mk_obj(rt->global), key, r[sp - 1], strict));
            break;
        }
        case OP_DEFVAR: { JV key = k[code[pc++]]; if (raw_own(rt->lex, key)) { char t[100]; throw_err(rt, PR_SYNTAXERROR, "Identifier %s has already been declared", what(rt, key, t, sizeof t)); goto exc; } if (has_key(rt, rt->global, key) <= 0) add_prop(rt, rt->global, key, UNDEF, PF_W | PF_E); break; }
        case OP_DEFLEX: { JV key = k[code[pc++]]; Prop *p = raw_own(rt->lex, key); if (p) { char t[100]; throw_err(rt, PR_SYNTAXERROR, "Identifier %s has already been declared", what(rt, key, t, sizeof t)); goto exc; } add_prop(rt, rt->lex, key, EMPTY, PF_ALL); break; }
        case OP_INITLEX: { Prop *p = raw_own(rt->lex, k[code[pc++]]); sp--; if (p) p->v = r[sp]; break; }
        case OP_PUSHENV: f->env = env_new(rt, code[pc++], f->env); break;
        case OP_POPENV: f->env = f->env->up; break;
        case OP_COPYENV: { Env *e = f->env, *n = env_new(rt, (int)e->h.x, e->up); memcpy(n->v, e->v, (size_t)e->h.x * sizeof(JV)); f->env = n; break; }
        case OP_GETPROP: {
            JV b = r[sp - 1], key = k[code[pc]];
            if (is_obj(b) && (CLS(OBJ(b)) == O_OBJECT)) { Prop *p = raw_own(OBJ(b), key); if (p && !(p->fl & PF_ACC)) { r[sp - 1] = p->v; pc++; break; } }
            f->pc = pc++;
            TRY(v = get_key(rt, b, key));
            r[sp - 1] = v;
            break;
        }
        case OP_GETPROP2: { f->pc = pc; TRY(v = get_key(rt, r[sp - 1], k[code[pc++]])); r[sp++] = v; break; }
        case OP_SETPROP: {
            JV b = r[sp - 2], key = k[code[pc]];
            if (is_obj(b) && CLS(OBJ(b)) == O_OBJECT) { Prop *p = raw_own(OBJ(b), key); if (p && (p->fl & (PF_ACC | PF_W)) == PF_W) { p->v = r[sp - 1]; r[sp - 2] = r[sp - 1]; sp--; pc++; break; } }
            f->pc = pc++;
            TRY(set_key(rt, b, key, r[sp - 1], strict));
            r[sp - 2] = r[sp - 1]; sp--;
            break;
        }
        case OP_GETELEM: {
            JV b = r[sp - 2], i = r[sp - 1];
            if (is_num(i) && is_cls(b, O_ARRAY)) { double d = num_of(i); JObj *a = OBJ(b); if (d >= 0 && d < a->alen && d < a->acap && d == (u32)d && a->arr[(u32)d] != EMPTY) { r[--sp - 1] = a->arr[(u32)d]; break; } }
            f->pc = pc;
            TRY(v = get_elem(rt, b, i));
            r[--sp - 1] = v;
            break;
        }
        case OP_GETELEM2: f->pc = pc; TRY(v = get_elem(rt, r[sp - 2], r[sp - 1])); r[sp - 1] = v; break;
        case OP_SETELEM: f->pc = pc; TRY(set_elem(rt, r[sp - 3], r[sp - 2], r[sp - 1], strict)); r[sp - 3] = r[sp - 1]; sp -= 2; break;
        case OP_DELPROP: case OP_DELELEM: {
            JV key;
            f->pc = pc;
            if (o == OP_DELPROP) key = k[code[pc++]]; else { TRY(key = to_key(rt, r[sp - 1])); sp--; }
            if (is_nullish(r[sp - 1])) { TYPE_ERR("Cannot convert undefined or null to object"); goto exc; }
            if (!is_obj(r[sp - 1])) { r[sp - 1] = JTRUE; break; }
            int d = delete_key(rt, OBJ(r[sp - 1]), key);
            if (d < 0) goto exc;
            if (!d && strict) { char t[100]; TYPE_ERR("Cannot delete property %s", what(rt, key, t, sizeof t)); goto exc; }
            r[sp - 1] = mk_bool(d);
            break;
        }
        case OP_CALL: {
            int n = code[pc];
            f->pc = pc; f->sp = sp;
            JV *a = r + sp - n;
            safe(rt);
            if (!is_callable(a[-1])) { not_fn(rt, f, pc - 1); goto exc; }
            TRY(v = js_call(rt, a[-1], a[-2], n, a));
            pc++;
            sp -= n + 1;
            r[sp - 1] = v;
            break;
        }
        case OP_CALLV: { f->pc = pc; f->sp = sp; safe(rt); JObj *a = OBJ(r[sp - 1]); if (!is_callable(r[sp - 2])) { not_fn(rt, f, pc - 1); goto exc; } TRY(v = js_call(rt, r[sp - 2], r[sp - 3], (int)a->alen, a->arr)); sp -= 2; r[sp - 1] = v; break; }
        case OP_NEW: { int n = code[pc]; f->pc = pc; f->sp = sp; safe(rt); JV *a = r + sp - n; if (!is_callable(a[-1])) { TYPE_ERR("The value is not a constructor"); goto exc; } TRY(v = js_new(rt, a[-1], n, a, a[-1])); pc++; sp -= n; r[sp - 1] = v; break; }
        case OP_NEWV: { f->pc = pc; f->sp = sp; safe(rt); JObj *a = OBJ(r[sp - 1]); TRY(v = js_new(rt, r[sp - 2], (int)a->alen, a->arr, r[sp - 2])); sp--; r[sp - 1] = v; break; }
        case OP_SUPERCALL: {
            f->pc = pc; f->sp = sp;
            JObj *a = OBJ(r[sp - 1]), *me = f->callee;
            while (me && ((Fn *)me->u)->flags & FN_ARROW) me = NULL;
            if (!me || !me->proto) { throw_err(rt, PR_SYNTAXERROR, "super() is only possible in the constructor of a derived class"); goto exc; }
            if (f->self != EMPTY) { throw_err(rt, PR_REFERENCEERROR, "super() was called twice"); goto exc; }
            TRY(v = js_new(rt, mk_obj(me->proto), (int)a->alen, a->arr, f->newt));
            f->self = v;
            TRY(init_fields(rt, me, v));
            r[sp - 1] = v;
            break;
        }
        case OP_ADD: { JV b = r[sp - 1], a = r[sp - 2]; if (is_num(a) && is_num(b)) { r[--sp - 1] = mk_num(num_of(a) + num_of(b)); break; } f->pc = pc; TRY(v = js_add(rt, a, b)); r[--sp - 1] = v; break; }
        case OP_SUB: NUM2(mk_num(x - y), -)
        case OP_MUL: NUM2(mk_num(x * y), *)
        case OP_DIV: NUM2(mk_num(x / y), /)
        case OP_MOD: NUM2(mk_num(y != 0 && x >= 0 && y > 0 && x < 2147483648.0 && y < 2147483648.0 && x == (int)x && y == (int)y ? (double)((int)x % (int)y) : fmod(x, y)), %)
        case OP_EXP: NUM2(mk_num(y != y || (fabs(x) == 1 && isinf(y)) ? NAN : pow(x, y)), ^)
        case OP_BAND: INT2(x & y)
        case OP_BOR: INT2(x | y)
        case OP_BXOR: INT2(x ^ y)
        case OP_SHL: INT2((s32)((u32)x << (y & 31)))
        case OP_SHR: INT2(x >> (y & 31))
        case OP_USHR: INT2((u32)x >> (y & 31))
        case OP_NEG: case OP_PLUS: case OP_TONUM: case OP_INC: case OP_DEC: { int ok = 1; double d = is_num(r[sp - 1]) ? num_of(r[sp - 1]) : to_num(rt, r[sp - 1], &ok); if (!ok) goto exc; r[sp - 1] = mk_num(o == OP_NEG ? -d : o == OP_INC ? d + 1 : o == OP_DEC ? d - 1 : d); break; }
        case OP_BNOT: { int ok; double d = to_num(rt, r[sp - 1], &ok); if (!ok) goto exc; r[sp - 1] = mk_num(~to_i32(d)); break; }
        case OP_NOT: r[sp - 1] = mk_bool(!to_bool(rt, r[sp - 1])); break;
        case OP_TYPEOF: r[sp - 1] = js_typeof(rt, r[sp - 1]); break;
        case OP_EQ: case OP_NE: TRY(v = loose_eq(rt, r[sp - 2], r[sp - 1])); r[--sp - 1] = o == OP_EQ ? v : mk_bool(v != JTRUE); break;
        case OP_SEQ: r[sp - 2] = mk_bool(strict_eq(rt, r[sp - 2], r[sp - 1])); sp--; break;
        case OP_SNE: r[sp - 2] = mk_bool(!strict_eq(rt, r[sp - 2], r[sp - 1])); sp--; break;
        case OP_LT: CMP(<, <)
        case OP_LE: CMP(<=, <=)
        case OP_GT: CMP(>, >)
        case OP_GE: CMP(>=, >=)
        case OP_IN: { f->pc = pc; if (!is_obj(r[sp - 1])) { TYPE_ERR("The right side of in is not an object"); goto exc; } JV key; TRY(key = to_key(rt, r[sp - 2])); int h = has_key(rt, OBJ(r[sp - 1]), key); if (h < 0) goto exc; r[--sp - 1] = mk_bool(h); break; }
        case OP_INSTANCEOF: f->pc = pc; TRY(v = instance_of(rt, r[sp - 2], r[sp - 1])); r[--sp - 1] = v; break;
        case OP_JMP: { int to = code[pc]; if (to < pc) { f->pc = pc; f->sp = sp; safe(rt); if (--rt->ticks < 0 && js_poll(rt)) goto exc; } pc = to; break; }
        case OP_JF: v = r[--sp]; if (v == JFALSE || (v != JTRUE && !to_bool(rt, v))) pc = code[pc]; else pc++; break;
        case OP_JT: v = r[--sp]; if (v == JTRUE || (v != JFALSE && to_bool(rt, v))) { int to = code[pc]; if (to < pc) { f->pc = pc; f->sp = sp; safe(rt); if (--rt->ticks < 0 && js_poll(rt)) goto exc; } pc = to; } else pc++; break;
        case OP_JFK: if (!to_bool(rt, r[sp - 1])) pc = code[pc]; else { sp--; pc++; } break;
        case OP_JTK: if (to_bool(rt, r[sp - 1])) pc = code[pc]; else { sp--; pc++; } break;
        case OP_JNNK: if (!is_nullish(r[sp - 1])) pc = code[pc]; else { sp--; pc++; } break;
        case OP_JNULLISH: if (is_nullish(r[sp - 1])) { sp--; pc = code[pc]; } else pc++; break;
        case OP_JNUNDEF: if (!is_undef(r[sp - 1])) pc = code[pc]; else { sp--; pc++; } break;
        case OP_NEWOBJ: r[sp++] = mk_obj(new_plain(rt)); break;
        case OP_NEWARR: r[sp++] = mk_obj(new_array(rt, 0)); break;
        case OP_APPEND: TRY(arr_push(rt, OBJ(r[sp - 2]), r[sp - 1])); sp--; break;
        case OP_HOLE: TRY(arr_push(rt, OBJ(r[sp - 1]), EMPTY)); break;
        case OP_SPREAD: f->pc = pc; TRY(spread(rt, OBJ(r[sp - 2]), r[sp - 1])); sp--; break;
        case OP_DEFPROP: { JV key = k[code[pc++]]; JObj *t = OBJ(r[sp - 2]); u32 i; if (key_index(key, &i) || raw_own(t, key)) { if (!define_own(rt, t, key, r[sp - 1], PF_ALL)) goto exc; } else add_prop(rt, t, key, r[sp - 1], PF_ALL); sp--; break; }
        case OP_DEFELEM: { JV key; f->pc = pc; TRY(key = to_key(rt, r[sp - 2])); int priv = is_str(key) && STR(key)->len && STR(key)->s[0] == '#' && is_str(r[sp - 2]) && r[sp - 2] == key; if (!is_obj(r[sp - 3])) { TYPE_ERR("Not an object"); goto exc; } if (is_cls(r[sp - 1], O_FUNC) && !is_str(((Fn *)OBJ(r[sp - 1])->u)->name) && OBJ(r[sp - 1])->h.b & OF_LAZY && is_str(key)) add_prop(rt, OBJ(r[sp - 1]), rt->atom[A_name], key, PF_C); if (!define_own(rt, OBJ(r[sp - 3]), key, r[sp - 1], priv ? PF_W : PF_ALL)) goto exc; sp -= 2; break; }
        case OP_DEFMETHOD: case OP_DEFGET: case OP_DEFSET: {
            JV key;
            int en = code[pc++] ? PF_E : 0;
            f->pc = pc - 1;
            TRY(key = to_key(rt, r[sp - 2]));
            JObj *t = OBJ(r[sp - 3]), *m = OBJ(r[sp - 1]);
            set_home(m, t);
            if (CLS(m) == O_FUNC && m->h.b & OF_LAZY && !is_str(((Fn *)m->u)->name) && is_str(key)) add_prop(rt, m, rt->atom[A_name], key, PF_C);
            if (o == OP_DEFMETHOD) { if (!define_own(rt, t, key, r[sp - 1], PF_W | PF_C | en)) goto exc; }
            else {
                Prop *p = find_own(rt, t, key);
                JV g = UNDEF, s = UNDEF;
                if (p && p->fl & PF_ACC) { g = OBJ(p->v)->arr[0]; s = OBJ(p->v)->arr[1]; }
                if (o == OP_DEFGET) g = r[sp - 1]; else s = r[sp - 1];
                if (!define_own(rt, t, key, mk_obj(new_pair(rt, g, s)), PF_C | PF_ACC | en)) goto exc;
            }
            sp -= 2;
            break;
        }
        case OP_COPYPROPS: {
            JV src = r[sp - 1];
            f->pc = pc;
            if (is_obj(src) || is_str(src)) {
                JObj *so = to_obj(rt, src), *ks = own_keys(rt, so, 7), *t = OBJ(r[sp - 2]);
                if (!ks) goto exc;
                for (u32 i = 0; i < ks->alen; i++) { TRY(v = get_from(rt, so, ks->arr[i], mk_obj(so))); if (!define_own(rt, t, ks->arr[i], v, PF_ALL)) goto exc; }
            }
            sp--;
            break;
        }
        case OP_OBJREST: {                                 /* [src] -> [src, the rest] */
            JObj *ex = OBJ(k[code[pc]]), *so, *t = new_plain(rt);
            f->pc = pc++;
            if (!(so = to_obj(rt, r[sp - 1]))) goto exc;
            r[sp++] = mk_obj(t);
            JObj *ks = own_keys(rt, so, 7);
            if (!ks) goto exc;
            for (u32 i = 0; i < ks->alen; i++) { int skip = 0; for (u32 q = 0; q < ex->alen; q++) skip |= ex->arr[q] == ks->arr[i]; if (skip) continue; TRY(v = get_from(rt, so, ks->arr[i], mk_obj(so))); if (!define_own(rt, t, ks->arr[i], v, PF_ALL)) goto exc; }
            break;
        }
        case OP_SETPROTO: v = r[--sp]; if (is_obj(v)) OBJ(r[sp - 1])->proto = OBJ(v); else if (v == JNULL) OBJ(r[sp - 1])->proto = NULL; break;
        case OP_CLOSURE: {
            Fn *q = fn->fns[code[pc++]];
            JObj *c = new_obj(rt, O_FUNC, rt->proto[PR_FUNCTION]);
            c->u = q; c->u2 = f->env; c->h.b = OF_LAZY;
            if (q->flags & FN_ARROW) { c->v = f->self; if (f->callee) c->arr = f->callee->arr; }
            r[sp++] = mk_obj(c);
            break;
        }
        case OP_CLASS: {                                   /* [super or EMPTY, constructor] -> [constructor, prototype] */
            JObj *c = OBJ(r[sp - 1]), *pr = new_plain(rt);
            JV su = r[sp - 2];
            f->pc = pc;
            if (su != EMPTY) {
                if (su == JNULL) pr->proto = NULL;
                else {
                    if (!is_callable(su)) { TYPE_ERR("The class extends a value that is no constructor"); goto exc; }
                    JV sp_;
                    TRY(sp_ = get_key(rt, su, rt->atom[A_prototype]));
                    if (!is_obj(sp_) && sp_ != JNULL) { TYPE_ERR("The class extends a value without a prototype"); goto exc; }
                    pr->proto = is_obj(sp_) ? OBJ(sp_) : NULL;
                    c->proto = OBJ(su);
                }
            }
            set_home(c, pr);
            add_prop(rt, c, rt->atom[A_prototype], mk_obj(pr), 0);
            add_prop(rt, pr, rt->atom[A_constructor], mk_obj(c), PF_W | PF_C);
            r[sp - 2] = mk_obj(c); r[sp - 1] = mk_obj(pr);
            break;
        }
        case OP_FIELDS: { JObj *fnc = OBJ(r[--sp]); set_home(fnc, OBJ(r[sp - 1])); add_prop(rt, OBJ(r[sp - 2]), rt->sym[Y_isConcat], mk_obj(fnc), 0); break; }
        case OP_SETNAME: break;
        case OP_FORIN: {                                   /* all enumerable names, own ones first */
            JObj *l = new_array(rt, 0), *it = new_obj(rt, O_ARRAY, NULL);
            f->pc = pc;
            v = r[sp - 1];
            if (!is_nullish(v)) {
                JObj *b = to_obj(rt, v), *q = b;
                r[sp - 1] = mk_obj(l);
                for (int g = 0; q && g < 100; q = q->proto, g++) {
                    if (q == rt->proto[PR_OBJECT] || q == rt->proto[PR_ARRAY] || q == rt->proto[PR_FUNCTION]) { int any = 0; for (u32 i = 0; i < q->np && !any; i++) any = q->props[i].key && q->props[i].fl & PF_E; if (!any) continue; }
                    JObj *ks = own_keys(rt, q, 5);
                    if (!ks) goto exc;
                    if (!g) l = ks; else for (u32 i = 0; i < ks->alen; i++) { int dup = 0; for (u32 z = 0; z < l->alen && !dup; z++) dup = l->arr[z] == ks->arr[i]; if (!dup) arr_push(rt, l, ks->arr[i]); }
                }
                arr_push(rt, it, mk_obj(l)); arr_push(rt, it, mk_num(0)); arr_push(rt, it, mk_obj(b));
            } else { arr_push(rt, it, mk_obj(l)); arr_push(rt, it, mk_num(0)); arr_push(rt, it, UNDEF); }
            r[sp - 1] = mk_obj(it);
            break;
        }
        case OP_FORINNEXT: {
            JObj *it = OBJ(r[sp - 1]), *l = OBJ(it->arr[0]);
            u32 i = (u32)num_of(it->arr[1]);
            while (i < l->alen && is_obj(it->arr[2]) && has_key(rt, OBJ(it->arr[2]), l->arr[i]) == 0) i++;      /* removed meanwhile */
            if (i >= l->alen) { pc = code[pc]; break; }
            it->arr[1] = mk_num(i + 1);
            r[sp++] = l->arr[i];
            pc++;
            break;
        }
        case OP_ITER: {                                    /* [value] -> [iterator, next]; an untouched array: [array, index] */
            int async = code[pc];
            f->pc = pc++;
            v = r[sp - 1];
            if (!async && plain_array(rt, v)) { r[sp++] = mk_num(0); break; }
            if (async) { JV m; TRY(m = is_nullish(v) ? UNDEF : get_key(rt, v, rt->sym[Y_asyncIterator])); if (is_callable(m)) { TRY(v = js_call(rt, m, v, 0, NULL)); r[sp - 1] = v; TRY(m = get_key(rt, v, rt->atom[A_next])); r[sp++] = m; break; } }
            JV nx = UNDEF;
            TRY(v = js_get_iter(rt, v, &nx));
            r[sp - 1] = v; r[sp++] = nx;
            break;
        }
        case OP_ITERNEXT: case OP_ITERVAL: {
            JV it = r[sp - 2], nx = r[sp - 1];
            int done = 0, to = o == OP_ITERNEXT ? code[pc] : 0;
            f->pc = pc; f->sp = sp;
            if (o == OP_ITERNEXT) pc++;
            if (is_num(nx)) { JObj *a = OBJ(it); u32 i = (u32)num_of(nx); if (i < a->alen) { v = i < a->acap && a->arr[i] != EMPTY ? a->arr[i] : UNDEF; r[sp - 1] = mk_num(i + 1); } else { done = 1; r[sp - 1] = UNDEF; v = UNDEF; } }
            else if (is_undef(nx) && o == OP_ITERVAL) { done = 1; v = UNDEF; }
            else { v = js_iter_next(rt, it, nx, &done); if (is_exc(v)) { r[sp - 1] = UNDEF; goto exc; } if (done) r[sp - 1] = UNDEF; }
            if (done && o == OP_ITERNEXT) { pc = to; break; }
            r[sp++] = v;
            break;
        }
        case OP_ITERREST: {
            JObj *a = new_array(rt, 0);
            JV it = r[sp - 2], nx = r[sp - 1];
            f->pc = pc;
            r[sp++] = mk_obj(a);
            if (is_num(nx)) { JObj *s = OBJ(it); for (u32 i = (u32)num_of(nx); i < s->alen; i++) TRY(arr_push(rt, a, i < s->acap && s->arr[i] != EMPTY ? s->arr[i] : UNDEF)); }
            else if (!is_undef(nx)) for (int done = 0;;) { TRY(v = js_iter_next(rt, it, nx, &done)); if (done) break; TRY(arr_push(rt, a, v)); }
            r[sp - 2] = UNDEF;
            break;
        }
        case OP_ITERCLOSE: f->pc = pc; if (!is_num(r[sp - 1]) && !is_undef(r[sp - 1])) js_iter_close(rt, r[sp - 2]); if (rt->killed) goto exc; sp -= 2; break;
        case OP_ITERCALL: f->pc = pc; TRY(v = js_call(rt, r[sp - 1], r[sp - 2], 0, NULL)); r[sp++] = v; break;
        case OP_ITERUNWRAP: { f->pc = pc; JV res = r[sp - 1], d; if (!is_obj(res)) { TYPE_ERR("The iterator result is not an object"); goto exc; } TRY(d = get_key(rt, res, rt->atom[A_done])); if (to_bool(rt, d)) { sp--; pc = code[pc]; break; } TRY(v = get_key(rt, res, rt->atom[A_value])); r[sp - 1] = v; pc++; break; }
        case OP_THROW: f->pc = pc - 1; rt->exc = r[--sp]; if (rt->exc == MK(T_INT, 2)) { f->pc = pc; return ((Gen *)(void *)f)->ret; } goto exc;
        case OP_RET: v = r[--sp]; f->pc = pc; return code[pc] ? f->res : v;
        case OP_GOSUB: r[sp++] = mk_num(pc + 1); pc = code[pc]; break;
        case OP_RETSUB: pc = (int)num_of(r[--sp]); break;
        case OP_YIELD: case OP_AWAIT: f->pc = pc; f->sp = sp; f->done = 0; return r[sp - 1];
        case OP_YIELDSTAR: {                               /* [iterator, next, received] */
            JV it = r[sp - 3], nx = r[sp - 2];
            int done;
            f->pc = pc;
            if (is_num(nx)) { JObj *a = OBJ(it); u32 i = (u32)num_of(nx); done = i >= a->alen; v = done ? UNDEF : get_idx(rt, it, i); r[sp - 2] = mk_num(i + 1); }
            else { JV q, d, x = r[sp - 1]; TRY(q = js_call(rt, nx, it, 1, &x)); if (!is_obj(q)) { TYPE_ERR("The iterator result is not an object"); goto exc; } TRY(d = get_key(rt, q, rt->atom[A_done])); done = to_bool(rt, d); TRY(v = get_key(rt, q, rt->atom[A_value])); }
            if (done) { sp -= 2; r[sp - 1] = v; break; }
            f->pc = pc - 1; f->sp = sp; f->done = 0;       /* comes back to this instruction with the received value on top */
            return v;
        }
        case OP_THIS: if (f->self == EMPTY) { throw_err(rt, PR_REFERENCEERROR, "super() must be called before this is used"); goto exc; } r[sp++] = f->self; break;
        case OP_NEWT: r[sp++] = f->newt; break;
        case OP_GETSUPER: { JObj *s = super_of(f); f->pc = pc; TRY(v = s ? get_from(rt, s, k[code[pc]], f->self) : UNDEF); pc++; r[sp++] = v; break; }
        case OP_GETSUPERELEM: { JObj *s = super_of(f); JV key; f->pc = pc; TRY(key = to_key(rt, r[sp - 1])); TRY(v = s ? get_from(rt, s, key, f->self) : UNDEF); r[sp - 1] = v; break; }
        case OP_SETSUPER: f->pc = pc; TRY(set_key(rt, r[sp - 2], k[code[pc]], r[sp - 1], strict)); pc++; r[sp - 2] = r[sp - 1]; sp--; break;
        case OP_REGEX: f->pc = pc; TRY(v = regex_new(rt, STR(k[code[pc]]), STR(k[code[pc + 1]]))); r[sp++] = v; pc += 2; break;
        case OP_TPLOBJ: break;
        case OP_TOSTR: if (!is_str(r[sp - 1])) { f->pc = pc; TRY(v = to_str(rt, r[sp - 1])); r[sp - 1] = v; } break;
        case OP_SETRES: f->res = r[--sp]; break;
        case OP_SAVEENV: r[code[pc++]] = f->env ? MK(T_INT, f->env) : UNDEF; break;
        case OP_LOADENV: v = r[code[pc++]]; f->env = is_undef(v) ? NULL : PTR(v); break;
        case OP_THROWCONST: { char t[100]; f->pc = pc; TYPE_ERR("Assignment to constant variable %s", what(rt, k[code[pc]], t, sizeof t)); goto exc; }
        case OP_REQOBJ: if (is_nullish(r[sp - 1])) { f->pc = pc; TYPE_ERR("Cannot destructure %s", r[sp - 1] == JNULL ? "null" : "undefined"); goto exc; } break;
        case OP_ARGREST: { JObj *a = new_array(rt, 0); for (int i = code[pc]; i < f->argc; i++) arr_push(rt, a, f->argv[i]); pc++; r[sp++] = mk_obj(a); break; }
        default: js_kill(rt, "Bad byte code"); goto exc;
        }
        continue;
    exc:
        if (rt->killed) { f->done = 1; return EXC; }
        {
            int at = pc - 1, hit = -1;
            for (int i = 0; i < fn->nh && hit < 0; i++) if (at >= fn->h[i].from && at < fn->h[i].to) { if (rt->exc == MK(T_INT, 2) && !(code[fn->h[i].at] == OP_LOADENV && code[fn->h[i].at + 2] == OP_INITLOC && code[fn->h[i].at + 4] == OP_GOSUB)) continue; hit = i; }
            if (hit < 0) { f->done = 1; if (rt->exc == MK(T_INT, 2)) { rt->exc = UNDEF; return ((Gen *)(void *)f)->send; } return EXC; }
            pc = fn->h[hit].at;
            sp = fn->nloc + fn->h[hit].sp;
            r[sp++] = rt->exc;
            rt->exc = UNDEF;
        }
    }
}

/* ==== scripts ================================================================================================= */
JV js_run(RT *rt, const u16 *s, int n, const char *url, int line, int is_eval)
{
    Arena a = { rt->m, NULL, 0 };
    Src *src = wa(rt->m, sizeof *src);
    src->s = wa(rt->m, (size_t)n * 2 + 2); memcpy(src->s, s, (size_t)n * 2);
    src->n = n; src->url = url ? wdup(rt->m, url) : NULL; src->next = rt->srcs; rt->srcs = src;
    rt->exc = UNDEF;
    JN *prog = js_parse(rt, &a, src->s, n, line ? line : 1, 0);
    Fn *f = prog ? js_compile(rt, prog, src, is_eval) : NULL;
    arena_free(&a);
    if (!f) return EXC;
    JObj *c = new_obj(rt, O_FUNC, rt->proto[PR_FUNCTION]);
    c->u = f;
    return call_closure(rt, c, mk_obj(rt->global), UNDEF, 0, NULL);
}
/* new Function(...), on... attributes: "(function name(params) {body})" */
JV js_make_function(RT *rt, const u16 *par, int np, const u16 *body, int nb, const char *url, int flags)
{
    static const char *const pre[] = { "function anonymous(", "async function anonymous(", "function* anonymous(" };
    const char *h = pre[flags & 3];
    int hl = (int)strlen(h), n = hl + np + nb + 8, k = 0;
    u16 *t = wa(rt->m, (size_t)n * 2);
    for (int i = 0; i < hl; i++) t[k++] = (u8)h[i];
    memcpy(t + k, par, (size_t)np * 2); k += np;
    t[k++] = '\n'; t[k++] = ')'; t[k++] = '{'; t[k++] = '\n';
    memcpy(t + k, body, (size_t)nb * 2); k += nb;
    t[k++] = '\n'; t[k++] = '}';
    Arena a = { rt->m, NULL, 0 };
    Src *src = wa(rt->m, sizeof *src);
    src->s = t; src->n = k; src->url = url ? wdup(rt->m, url) : NULL; src->next = rt->srcs; rt->srcs = src;
    rt->exc = UNDEF;
    JN *prog = js_parse(rt, &a, t, k, 1, 1);
    Fn *f = prog ? js_compile(rt, prog, src, 1) : NULL;
    arena_free(&a);
    if (!f) return EXC;
    JObj *c = new_obj(rt, O_FUNC, rt->proto[PR_FUNCTION]);
    c->u = f;
    return call_closure(rt, c, mk_obj(rt->global), UNDEF, 0, NULL);
}
JV err_text(RT *rt, JV e)
{
    if (is_cls(e, O_ERROR)) {
        JV n = get_c(rt, e, "name"), m = get_c(rt, e, "message"), s = get_c(rt, e, "stack");
        Buf b = { rt->m, NULL, 0, 0 };
        char *x = to_u8(rt, n, NULL), *y = to_u8(rt, m, NULL), *z = is_str(s) ? to_u8(rt, s, NULL) : NULL;
        bstr(&b, x); bstr(&b, ": "); bstr(&b, y);
        if (z && *z) { bch(&b, '\n'); bstr(&b, z); }
        JV r = str_c(rt, bdone(&b));
        wf(rt->m, x); wf(rt->m, y); wf(rt->m, z); wf(rt->m, b.p);
        rt->exc = UNDEF;
        return r;
    }
    if (is_sym(e)) return str_c(rt, "a symbol");
    JV r = to_str(rt, e);
    if (is_exc(r)) { rt->exc = UNDEF; return str_c(rt, "an object"); }
    return r;
}
RT *js_new_rt(Page *p)
{
    RT *rt = wa(&p->mem, sizeof *rt);
    rt->pg = p; rt->m = &p->mem;
    rt->exc = rt->newt = rt->throw_type = UNDEF;
    rt->gc_step = 60000; rt->gc_at = p->mem.used + 24 * 1024 * 1024;
    rt->ticks = 20000; rt->deadline = 1e300;
    rt->stkcap = 200000;
    rt->stk = wan(rt->m, (size_t)rt->stkcap, sizeof(JV));
    static const char *const at[] = { "", "*", "default", "return", "throw", "anonymous", "static", "catch", "new",
#define X(n) #n,
ATOMS(X)
#undef X
    };
    for (int i = 0; i < A_COUNT; i++) rt->atom[i] = intern_c(rt, at[i]);
    for (int i = 0; i < 256; i++) { u16 c = (u16)i; rt->small[i] = intern_u16(rt, &c, 1); }
    static const char *const sy[] = { "Symbol.iterator", "Symbol.asyncIterator", "Symbol.hasInstance", "Symbol.toPrimitive", "Symbol.toStringTag", "Symbol.species", "Symbol.isConcatSpreadable", "Symbol.unscopables", "Symbol.match", "Symbol.replace", "Symbol.split", "Symbol.search", "Symbol.matchAll" };
    for (int i = 0; i < Y_COUNT; i++) rt->sym[i] = sym_new(rt, sy[i]);
    if (p->host.random) p->host.random(p->host.ctx, rt->rnd, sizeof rt->rnd); 
    rt->rnd[0] |= 1; rt->rnd[1] ^= 0x9E3779B97F4A7C15ull;
    lib_init(rt);
    lib2_init(rt);
    return rt;
}
