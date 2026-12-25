/*
 * jslib2.c - the standard library, second part: Map, Set, WeakMap and WeakSet
 * (which hold on to their keys here), generators, promises and the job queue,
 * ArrayBuffer, typed arrays and DataView, Reflect, Proxy; and what the
 * garbage collector has to know about all these.
 */
#include "js.h"

#define F(n) static JV n(RT *rt, JV self, int argc, JV *argv, int magic)
#define UNUSED (void)rt; (void)self; (void)argc; (void)argv; (void)magic
#define DBL(d, v) double d; { int ok_; d = to_num(rt, v, &ok_); if (!ok_) return EXC; }
#define INT_(d, v) double d; { int ok_; d = to_int(rt, v, &ok_); if (!ok_) return EXC; }
JObj *js_ctor(RT *rt, const char *name, NativeFn f, int argc, int magic, JObj *proto);
typedef struct { const char *n; NativeFn f; u8 argc, magic; } FnDef;
static void fns(RT *rt, JObj *o, const FnDef *d, int n) { for (int i = 0; i < n; i++) def_fn(rt, o, d[i].n, d[i].f, d[i].argc, d[i].magic); }
#define FNS(o, ...) do { static const FnDef t_[] = { __VA_ARGS__ }; fns(rt, o, t_, COUNT(t_)); } while (0)

/* ==== Map and Set: entries in the order they came; a removed one leaves EMPTY ==== */
static u32 vhash(RT *rt, JV v)
{
    if (is_str(v)) { JStr *s = flat(rt, STR(v)); if (!s->hash) { u32 h = 2166136261u; for (u32 i = 0; i < s->len; i++) h = (h ^ s->s[i]) * 16777619u; s->hash = (h ^ h >> 15) | 1; } return s->hash; }
    if (is_num(v) && num_of(v) == 0) v = mk_num(0);
    return (u32)((v ^ v >> 29) * 0x9E3779B97F4A7C15ull >> 36);
}
static int map_find(RT *rt, Map *m, JV k)
{
    if (!m->hcap) return -1;
    for (u32 h = vhash(rt, k) & (u32)(m->hcap - 1); m->hash[h]; h = (h + 1) & (u32)(m->hcap - 1)) { int i = m->hash[h] - 1; if (m->kv[2 * i] != EMPTY && same_value0(rt, m->kv[2 * i], k)) return i; }
    return -1;
}
static void map_rehash(RT *rt, Map *m, int compact)
{
    if (compact) { int k = 0; for (int i = 0; i < m->n; i++) if (m->kv[2 * i] != EMPTY) { m->kv[2 * k] = m->kv[2 * i]; m->kv[2 * k + 1] = m->kv[2 * i + 1]; k++; } m->n = k; }
    while (m->hcap < m->cap * 2) m->hcap = m->hcap ? m->hcap * 2 : 16;
    wf(rt->m, m->hash);
    m->hash = wan(rt->m, (size_t)m->hcap, sizeof(int));
    for (int i = 0; i < m->n; i++) if (m->kv[2 * i] != EMPTY) { u32 h = vhash(rt, m->kv[2 * i]) & (u32)(m->hcap - 1); while (m->hash[h]) h = (h + 1) & (u32)(m->hcap - 1); m->hash[h] = i + 1; }
}
static void map_set(RT *rt, JObj *o, JV k, JV v)
{
    Map *m = o->u;
    int i = map_find(rt, m, k);
    if (i >= 0) { m->kv[2 * i + 1] = v; return; }
    if (m->n >= m->cap) {
        /* open iterators count entries by number, so removed ones are only squeezed out when nobody walks (o->h.x) or there are far too many */
        if (m->live < m->n / 2 && (!o->h.x || m->n > 8 * m->live + 4096)) map_rehash(rt, m, 1);
        else { m->cap = m->cap ? m->cap * 2 : 8; m->kv = wr(rt->m, m->kv, (size_t)m->cap * 2 * sizeof(JV)); map_rehash(rt, m, 0); }
    }
    if (is_num(k) && num_of(k) == 0) k = mk_num(0);
    m->kv[2 * m->n] = k; m->kv[2 * m->n + 1] = v;
    u32 h = vhash(rt, k) & (u32)(m->hcap - 1);
    while (m->hash[h]) h = (h + 1) & (u32)(m->hcap - 1);
    m->hash[h] = ++m->n;
    m->live++;
}
static JV this_map(RT *rt, JV self, int magic) { int c = (magic & 15) + O_MAP; if (!is_cls(self, c)) return TYPE_ERR("Not a %s", c == O_MAP ? "Map" : c == O_SET ? "Set" : c == O_WMAP ? "WeakMap" : "WeakSet"); return UNDEF; }
F(map_ctor)
{
    UNUSED;
    static const int pr[] = { PR_MAP, PR_SET, PR_WMAP, PR_WSET };
    if (!is_obj(rt->newt)) return TYPE_ERR("The constructor needs new");
    JObj *o = new_obj(rt, O_MAP + magic, proto_for(rt, rt->newt, pr[magic]));
    o->u = wa(rt->m, sizeof(Map));
    if (is_nullish(ARG(0))) return mk_obj(o);
    JV next, it = js_get_iter(rt, argv[0], &next);
    CHECK(it);
    for (int done;;) {
        JV e = js_iter_next(rt, it, next, &done), v = JTRUE;
        CHECK(e);
        if (done) break;
        if (!(magic & 1)) { if (!is_obj(e)) return TYPE_ERR("An entry is not an object"); v = get_idx(rt, e, 1); CHECK(v); e = get_idx(rt, e, 0); CHECK(e); }
        if (magic >= 2 && !is_obj(e)) return TYPE_ERR("Invalid key of a weak collection");
        map_set(rt, o, e, v);
    }
    return mk_obj(o);
}
F(map_op)                                                      /* magic: class | op << 4: 0 get, 1 set, 2 add, 3 has, 4 delete, 5 clear, 6 size */
{
    UNUSED;
    CHECK(this_map(rt, self, magic));
    JObj *o = OBJ(self);
    Map *m = o->u;
    int i;
    switch (magic >> 4) {
    case 0: i = map_find(rt, m, ARG(0)); return i < 0 ? UNDEF : m->kv[2 * i + 1];
    case 1: case 2: if ((magic & 15) >= 2 && !is_obj(ARG(0)) && !is_sym(ARG(0))) return TYPE_ERR("Invalid key of a weak collection"); map_set(rt, o, ARG(0), magic >> 4 == 1 ? ARG(1) : JTRUE); return self;
    case 3: return mk_bool(map_find(rt, m, ARG(0)) >= 0);
    case 4: i = map_find(rt, m, ARG(0)); if (i < 0) return JFALSE; m->kv[2 * i] = EMPTY; m->kv[2 * i + 1] = UNDEF; m->live--; return JTRUE;
    case 5: for (i = 0; i < m->n; i++) { m->kv[2 * i] = EMPTY; m->kv[2 * i + 1] = UNDEF; } m->live = 0; if (!o->h.x) { m->n = 0; map_rehash(rt, m, 0); } return UNDEF;
    }
    return mk_num(m->live);
}
F(map_foreach) { UNUSED; CHECK(this_map(rt, self, magic)); if (!is_callable(ARG(0))) return TYPE_ERR("The argument is not a function"); JObj *o = OBJ(self); Map *m = o->u; o->h.x++; for (int i = 0; i < m->n; i++) { if (m->kv[2 * i] == EMPTY) continue; JV k = m->kv[2 * i], a[3] = { magic ? k : m->kv[2 * i + 1], k, self }, r = js_call(rt, argv[0], ARG(1), 3, a); if (is_exc(r)) { o->h.x--; return EXC; } } o->h.x--; return UNDEF; }
F(map_iter) { UNUSED; CHECK(this_map(rt, self, magic)); JObj *it = new_obj(rt, O_ITER, rt->proto[PR_ITER]); it->proto = OBJ(get_c(rt, mk_obj(rt->global), "\001mi")); it->v = self; it->h.x = (u32)(magic >> 4); OBJ(self)->h.x++; return mk_obj(it); }      /* 0 values, 1 keys, 2 entries */
F(mapiter_next)
{
    UNUSED;
    if (!is_cls(self, O_ITER)) return TYPE_ERR("Not an iterator");
    JObj *it = OBJ(self);
    if (is_undef(it->v)) return iter_result(rt, UNDEF, 1);
    JObj *o = OBJ(it->v);
    Map *m = o->u;
    int i = (int)(uintptr_t)it->u;
    while (i < m->n && m->kv[2 * i] == EMPTY) i++;
    if (i >= m->n) { it->v = UNDEF; if (o->h.x) o->h.x--; return iter_result(rt, UNDEF, 1); }
    it->u = (void *)(uintptr_t)(i + 1);
    JV k = m->kv[2 * i], v = CLS(o) == O_SET ? k : m->kv[2 * i + 1];
    if (it->h.x == 1) return iter_result(rt, k, 0);
    if (it->h.x == 0) return iter_result(rt, v, 0);
    JObj *e = new_array(rt, 2);
    arr_push(rt, e, k); arr_push(rt, e, v);
    return iter_result(rt, mk_obj(e), 0);
}
F(set_algebra)                                                 /* 0 union, 1 intersection, 2 difference, 3 isSubsetOf, 4 isSupersetOf, 5 isDisjointFrom, 6 symmetricDifference */
{
    UNUSED;
    if (!is_cls(self, O_SET) || !is_cls(ARG(0), O_SET)) return TYPE_ERR("Not a Set");
    Map *a = OBJ(self)->u, *b = OBJ(argv[0])->u;
    JObj *r = new_obj(rt, O_SET, rt->proto[PR_SET]);
    r->u = wa(rt->m, sizeof(Map));
    for (int i = 0; i < a->n; i++) { JV k = a->kv[2 * i]; if (k == EMPTY) continue; int in = map_find(rt, b, k) >= 0; if (magic == 3 && !in) return JFALSE; if (magic == 5 && in) return JFALSE; if (magic == 0 || (magic == 1 && in) || ((magic == 2 || magic == 6) && !in)) map_set(rt, r, k, JTRUE); }
    if (magic == 3 || magic == 5) return JTRUE;
    if (magic == 4 || magic == 0 || magic == 6) for (int i = 0; i < b->n; i++) { JV k = b->kv[2 * i]; if (k == EMPTY) continue; int in = map_find(rt, a, k) >= 0; if (magic == 4 && !in) return JFALSE; if (magic == 0 || (magic == 6 && !in)) map_set(rt, r, k, JTRUE); }
    return magic == 4 ? JTRUE : mk_obj(r);
}
F(weakref) { UNUSED; if (magic) return is_obj(self) ? OBJ(self)->v : UNDEF; JObj *o = new_obj(rt, O_OBJECT, is_obj(rt->newt) ? proto_for(rt, rt->newt, PR_OBJECT) : NULL); o->v = ARG(0); return mk_obj(o); }
F(noop) { UNUSED; return UNDEF; }

/* ==== generators ============================================================================ */
F(gen_op)                                                      /* 0 next, 1 throw, 2 return */
{
    UNUSED;
    if (!is_cls(self, O_GEN)) return TYPE_ERR("Not a generator");
    Gen *g = OBJ(self)->u;
    JV v = gen_resume(rt, OBJ(self), ARG(0), magic);
    CHECK(v);
    return iter_result(rt, v, g->state == 3);
}

/* ==== promises ================================================================================ */
/* o->h.x: 0 waiting, 1 fulfilled, 2 rejected, 3 settled by another promise; v: the value; arr: triples (ok, bad, next) */
JObj *promise_new(RT *rt) { return new_obj(rt, O_PROMISE, rt->proto[PR_PROMISE]); }
void job_add(RT *rt, int kind, JV a, JV b, JV c, JV d) { Job *j = wa(rt->m, sizeof *j); j->kind = kind; j->a = a; j->b = b; j->c = c; j->d = d; if (rt->jobs_end) rt->jobs_end->next = j; else rt->jobs = j; rt->jobs_end = j; }
enum { J_REACT, J_THEN };
static void react(RT *rt, JObj *p, JV ok, JV bad, JV next) { job_add(rt, J_REACT, p->h.x == 1 ? ok : bad, p->v, next, mk_num(p->h.x)); }
static void settle(RT *rt, JObj *p, int st, JV v)
{
    if (p->h.x == 1 || p->h.x == 2) return;
    p->h.x = (u32)st; p->v = v;
    for (u32 i = 0; i + 2 < p->alen; i += 3) react(rt, p, p->arr[i], p->arr[i + 1], p->arr[i + 2]);
    if (st == 2 && !p->alen) { JV keep = v; (void)keep; job_add(rt, 2, mk_obj(p), UNDEF, UNDEF, mk_num(0)); }
    p->alen = 0;
}
void promise_reject(RT *rt, JObj *p, JV e) { settle(rt, p, 2, e); }
/* the pair of functions a promise's maker gets: bound natives [p] with a common "already used" flag */
F(p_settle) { UNUSED; JObj *box = OBJ(self); if (box->alen > 1) return UNDEF; arr_push(rt, box, JTRUE); JObj *p = OBJ(box->arr[0]); if (magic) promise_reject(rt, p, ARG(0)); else promise_resolve(rt, p, ARG(0)); return UNDEF; }
static JV bound(RT *rt, NativeFn f, int magic, JV self, JV a1, int extra)
{
    JObj *o = new_obj(rt, O_BOUND, rt->proto[PR_FUNCTION]), *t = new_array(rt, 3);
    arr_push(rt, t, mk_obj(new_fn(rt, "", f, 1, magic))); arr_push(rt, t, self);
    if (extra) arr_push(rt, t, a1);
    o->arr = t->arr; o->alen = t->alen; o->acap = t->acap; t->arr = NULL; t->alen = t->acap = 0;
    return mk_obj(o);
}
static void resolvers(RT *rt, JObj *p, JV *ok, JV *bad) { JObj *box = new_array(rt, 2); arr_push(rt, box, mk_obj(p)); *ok = bound(rt, p_settle, 0, mk_obj(box), UNDEF, 0); *bad = bound(rt, p_settle, 1, mk_obj(box), UNDEF, 0); }
void promise_resolve(RT *rt, JObj *p, JV v)
{
    if (p->h.x == 1 || p->h.x == 2) return;
    if (is_obj(v)) {
        if (OBJ(v) == p) { TYPE_ERR("A promise cannot be resolved with itself"); JV e = rt->exc; rt->exc = UNDEF; settle(rt, p, 2, e); return; }
        JV th = get_key(rt, v, rt->atom[A_then]);
        if (is_exc(th)) { JV e = rt->exc; rt->exc = UNDEF; if (!rt->killed) settle(rt, p, 2, e); return; }
        if (is_callable(th)) { p->h.x = 3; job_add(rt, J_THEN, mk_obj(p), v, th, UNDEF); return; }
    }
    settle(rt, p, 1, v);
}
void promise_then(RT *rt, JObj *p, JV ok, JV bad, JObj *next)
{
    JV n = next ? mk_obj(next) : UNDEF;
    p->h.b |= 64;                                              /* somebody listens: no "unhandled rejection" */
    if (p->h.x == 1 || p->h.x == 2) { react(rt, p, ok, bad, n); return; }
    arr_push(rt, p, ok); arr_push(rt, p, bad); arr_push(rt, p, n);
}
/* an async function: runs until it waits for something (v EMPTY: the start) */
F(await_done) { UNUSED; JObj *g = OBJ(self); Gen *q = g->u; JV r = gen_resume(rt, g, ARG(0), magic); if (is_exc(r)) { if (rt->killed) return EXC; JV e = rt->exc; rt->exc = UNDEF; promise_reject(rt, q->promise, e); } else if (q->state == 3) promise_resolve(rt, q->promise, r); else js_await(rt, g, r); return UNDEF; }
void js_await(RT *rt, JObj *g, JV v)
{
    if (v == EMPTY) { JV u = UNDEF; await_done(rt, mk_obj(g), 1, &u, 0); return; }
    JObj *p;
    if (is_cls(v, O_PROMISE)) p = OBJ(v); else { p = promise_new(rt); promise_resolve(rt, p, v); }
    promise_then(rt, p, bound(rt, await_done, 0, mk_obj(g), UNDEF, 0), bound(rt, await_done, 1, mk_obj(g), UNDEF, 0), NULL);
}
void js_jobs(RT *rt)
{
    if (rt->in_jobs) return;
    rt->in_jobs = 1;
    for (int n = 0; rt->jobs && !rt->killed; n++) {
        Job *j = rt->jobs;
        volatile JV a = j->a, b = j->b, c = j->c, d = j->d;    /* on the stack for the collector */
        int kind = j->kind;
        rt->jobs = j->next;
        if (!rt->jobs) rt->jobs_end = NULL;
        wf(rt->m, j);
        if (kind == J_REACT) {
            JV fn = a, v = b;
            int st = (int)num_of(d);
            JObj *next = is_obj(c) ? OBJ(c) : NULL;
            if (is_callable(fn)) {
                JV r = js_call(rt, fn, UNDEF, 1, &v);
                if (is_exc(r)) { if (rt->killed) break; JV e = rt->exc; rt->exc = UNDEF; if (next) promise_reject(rt, next, e); }
                else if (next) promise_resolve(rt, next, r);
            } else if (next) { if (st == 1) promise_resolve(rt, next, v); else promise_reject(rt, next, v); }
        } else if (kind == J_THEN) {
            JV f[2];
            JObj *p = OBJ(a);
            p->h.x = 0;
            resolvers(rt, p, &f[0], &f[1]);
            JV r = js_call(rt, c, b, 2, f);
            if (is_exc(r) && !rt->killed) { JV e = rt->exc; rt->exc = UNDEF; js_call(rt, f[1], UNDEF, 1, &e); }
        } else if (rt->jobs && num_of(d) < 20) job_add(rt, kind, a, b, c, mk_num(num_of(d) + 1));      /* late: somebody may still listen */
        else if (!(OBJ(a)->h.b & 64)) { JV t = err_text(rt, OBJ(a)->v); char *s = to_u8(rt, t, NULL); page_log(rt->pg, "Uncaught (in promise) %s", s); wf(rt->m, s); }
    }
    if (rt->killed) while (rt->jobs) { Job *j = rt->jobs; rt->jobs = j->next; wf(rt->m, j); }
    if (!rt->jobs) rt->jobs_end = NULL;
    rt->in_jobs = 0;
}
/* async generators: requests [mode, value, promise] wait in arr while one is worked on */
static void agen_go(RT *rt, JObj *g, JV v, int mode);
F(agen_cont) { UNUSED; agen_go(rt, OBJ(self), ARG(0), magic); return rt->killed ? EXC : UNDEF; }
static void agen_answer(RT *rt, JObj *g, JV v, int how)          /* 0 a value, 1 the end, 2 an exception */
{
    JV k = mk_obj(g), pr = g->arr[2];
    for (u32 i = 3; i < g->alen; i++) g->arr[i - 3] = g->arr[i];
    g->alen -= 3;
    ((Gen *)g->u)->busy = 0;
    if (how == 2) promise_reject(rt, OBJ(pr), v); else promise_resolve(rt, OBJ(pr), iter_result(rt, v, how));
    (void)*(volatile JV *)&k;
}
static void agen_go(RT *rt, JObj *g, JV v, int mode)
{
    Gen *q = g->u;
    for (;;) {
        q->busy = 1;
        JV r = gen_resume(rt, g, v, mode);
        if (is_exc(r)) { if (rt->killed) return; JV e = rt->exc; rt->exc = UNDEF; agen_answer(rt, g, e, 2); }
        else if (gen_awaits(g)) {
            JObj *p;
            if (is_cls(r, O_PROMISE)) p = OBJ(r); else { p = promise_new(rt); promise_resolve(rt, p, r); }
            promise_then(rt, p, bound(rt, agen_cont, 0, mk_obj(g), UNDEF, 0), bound(rt, agen_cont, 1, mk_obj(g), UNDEF, 0), NULL);
            return;
        } else agen_answer(rt, g, r, q->state == 3);
        if (q->busy || !g->alen) return;
        mode = (int)num_of(g->arr[0]); v = g->arr[1];
    }
}
F(agen_op)
{
    UNUSED;
    if (!is_cls(self, O_GEN)) return TYPE_ERR("Not a generator");
    JObj *g = OBJ(self), *p = promise_new(rt);
    JV k = mk_obj(p);
    arr_push(rt, g, mk_num(magic)); arr_push(rt, g, ARG(0)); arr_push(rt, g, k);
    if (!((Gen *)g->u)->busy && ((Gen *)g->u)->state != 2) agen_go(rt, g, g->arr[1], (int)num_of(g->arr[0]));
    return rt->killed ? EXC : k;
}
F(self_) { UNUSED; return self; }
F(promise_ctor)
{
    UNUSED;
    if (!is_obj(rt->newt)) return TYPE_ERR("Promise needs new");
    if (!is_callable(ARG(0))) return TYPE_ERR("The argument is not a function");
    JObj *p = promise_new(rt);
    p->proto = proto_for(rt, rt->newt, PR_PROMISE);
    JV f[2];
    resolvers(rt, p, &f[0], &f[1]);
    JV r = js_call(rt, argv[0], UNDEF, 2, f);
    if (is_exc(r)) { if (rt->killed) return EXC; JV e = rt->exc; rt->exc = UNDEF; js_call(rt, f[1], UNDEF, 1, &e); }
    return mk_obj(p);
}
F(promise_then_) { UNUSED; if (!is_cls(self, O_PROMISE)) return TYPE_ERR("Not a promise"); JObj *n = promise_new(rt); n->proto = OBJ(self)->proto; promise_then(rt, OBJ(self), magic ? UNDEF : ARG(0), magic ? ARG(0) : ARG(1), n); return mk_obj(n); }
F(fin_value) { UNUSED; if (magic) return js_throw(rt, self); return self; }
F(fin_run) { UNUSED; JV r = js_call(rt, self, UNDEF, 0, NULL); CHECK(r); JObj *p = promise_new(rt), *n = promise_new(rt); promise_resolve(rt, p, r); promise_then(rt, p, bound(rt, fin_value, magic, ARG(0), UNDEF, 0), UNDEF, n); return mk_obj(n); }
F(promise_finally) { UNUSED; if (!is_cls(self, O_PROMISE)) return TYPE_ERR("Not a promise"); JV f = ARG(0); JObj *n = promise_new(rt); if (!is_callable(f)) promise_then(rt, OBJ(self), f, f, n); else promise_then(rt, OBJ(self), bound(rt, fin_run, 0, f, UNDEF, 0), bound(rt, fin_run, 1, f, UNDEF, 0), n); return mk_obj(n); }
F(promise_static) { UNUSED; if (!magic && is_cls(ARG(0), O_PROMISE)) return argv[0]; JObj *p = promise_new(rt); if (magic) promise_reject(rt, p, ARG(0)); else promise_resolve(rt, p, ARG(0)); return mk_obj(p); }
/* all, allSettled, any: self = [result promise, values, left, kind], a1 = the index */
F(all_step)
{
    UNUSED;
    JObj *b = OBJ(self), *vals = OBJ(b->arr[1]), *res = OBJ(b->arr[0]);
    u32 i = (u32)num_of(ARG(0));
    int kind = (int)num_of(b->arr[3]);
    JV v = ARG(1);
    if (kind == 1) { JObj *o = new_plain(rt); def(rt, o, "status", rt->atom[magic ? A_rejected : A_fulfilled], PF_ALL); def(rt, o, magic ? "reason" : "value", v, PF_ALL); v = mk_obj(o); }
    CHECK(set_idx(rt, vals, i, v));
    b->arr[2] = mk_num(num_of(b->arr[2]) - 1);
    if (num_of(b->arr[2]) == 0) {
        if (kind == 2) { throw_err(rt, PR_AGGREGATEERROR, "All promises were rejected"); JV e = rt->exc; rt->exc = UNDEF; def(rt, OBJ(e), "errors", mk_obj(vals), PF_W | PF_C); promise_reject(rt, res, e); }
        else promise_resolve(rt, res, mk_obj(vals));
    }
    return UNDEF;
}
F(promise_all)                                                 /* 0 all, 1 allSettled, 2 any, 3 race */
{
    UNUSED;
    JObj *res = promise_new(rt), *vals = new_array(rt, 0), *box = new_array(rt, 4);
    JV next, it = js_get_iter(rt, ARG(0), &next), ok, bad;
    CHECK(it);
    arr_push(rt, box, mk_obj(res)); arr_push(rt, box, mk_obj(vals)); arr_push(rt, box, mk_num(1)); arr_push(rt, box, mk_num(magic));
    resolvers(rt, res, &ok, &bad);
    int i = 0;
    for (int done;; i++) {
        JV v = js_iter_next(rt, it, next, &done);
        if (is_exc(v)) { if (rt->killed) return EXC; JV e = rt->exc; rt->exc = UNDEF; promise_reject(rt, res, e); return mk_obj(res); }
        if (done) break;
        JV pv = promise_static(rt, UNDEF, 1, &v, 0);
        JObj *p = OBJ(pv);
        if (magic == 3) { promise_then(rt, p, ok, bad, NULL); continue; }
        arr_push(rt, vals, UNDEF);
        box->arr[2] = mk_num(num_of(box->arr[2]) + 1);
        JV f = magic == 2 ? ok : bound(rt, all_step, 0, mk_obj(box), mk_num(i), 1), g = magic == 0 ? bad : bound(rt, all_step, 1, mk_obj(box), mk_num(i), 1);
        promise_then(rt, p, f, g, NULL);
    }
    if (magic != 3) { box->arr[2] = mk_num(num_of(box->arr[2]) - 1); if (num_of(box->arr[2]) == 0) { if (magic == 2) { throw_err(rt, PR_AGGREGATEERROR, "All promises were rejected"); JV e = rt->exc; rt->exc = UNDEF; promise_reject(rt, res, e); } else promise_resolve(rt, res, mk_obj(vals)); } }
    return mk_obj(res);
}
F(promise_with) { UNUSED; JObj *p = promise_new(rt), *o = new_plain(rt); JV a, b; resolvers(rt, p, &a, &b); def(rt, o, "promise", mk_obj(p), PF_ALL); def(rt, o, "resolve", a, PF_ALL); def(rt, o, "reject", b, PF_ALL); return mk_obj(o); }
F(g_microtask) { UNUSED; if (!is_callable(ARG(0))) return TYPE_ERR("The argument is not a function"); job_add(rt, J_REACT, argv[0], UNDEF, UNDEF, mk_num(1)); return UNDEF; }

/* ==== ArrayBuffer, typed arrays, DataView ============================================================================ */
/* a buffer: u the bytes, h.x their number. A view: v the buffer, alen the elements, u the offset in bytes, u2 the type (arr stays NULL) */
enum { TA_I8, TA_U8, TA_U8C, TA_I16, TA_U16, TA_I32, TA_U32, TA_F32, TA_F64 };
static const u8 ta_size[] = { 1, 1, 1, 2, 2, 4, 4, 4, 8 };
u32 typed_len(JObj *o) { return o->alen; }
static u8 *ta_at(JObj *o, u32 i) { JObj *b = OBJ(o->v); int t = (int)(uintptr_t)o->u2; u64 at = (u64)(uintptr_t)o->u + (u64)i * ta_size[t]; return at + ta_size[t] <= b->h.x ? (u8 *)b->u + at : NULL; }
static JV ta_read(const u8 *p, int t) { switch (t) { case TA_I8: return mk_num((signed char)*p); case TA_U8: case TA_U8C: return mk_num(*p); case TA_I16: { int16_t v; memcpy(&v, p, 2); return mk_num(v); } case TA_U16: { u16 v; memcpy(&v, p, 2); return mk_num(v); } case TA_I32: { s32 v; memcpy(&v, p, 4); return mk_num(v); } case TA_U32: { u32 v; memcpy(&v, p, 4); return mk_num(v); } case TA_F32: { float v; memcpy(&v, p, 4); return mk_num(v); } } double d; memcpy(&d, p, 8); return mk_num(d); }
static void ta_write(u8 *p, int t, double d)
{
    if (t == TA_F32) { float f = (float)d; memcpy(p, &f, 4); return; }
    if (t == TA_F64) { memcpy(p, &d, 8); return; }
    if (t == TA_U8C) { *p = (u8)(d != d || d <= 0 ? 0 : d >= 255 ? 255 : nearbyint(d)); return; }
    s32 v = to_i32(d);
    memcpy(p, &v, ta_size[t]);                                 /* little endian */
}
int typed_get(JObj *o, u32 i, JV *v) { if (i >= o->alen) return 0; u8 *p = ta_at(o, i); if (!p) return 0; *v = ta_read(p, (int)(uintptr_t)o->u2); return 1; }
JV typed_set(RT *rt, JObj *o, u32 i, JV v) { DBL(d, v); if (i >= o->alen) return UNDEF; u8 *p = ta_at(o, i); if (p) ta_write(p, (int)(uintptr_t)o->u2, d); return UNDEF; }
#define MAX_BUF (1u << 28)
static JObj *buf_new(RT *rt, u32 n) { JObj *b = new_obj(rt, O_ABUF, rt->proto[PR_ABUF]); b->u = wa(rt->m, n ? n : 1); b->h.x = n; return b; }
F(abuf_ctor) { UNUSED; if (!is_obj(rt->newt)) return TYPE_ERR("ArrayBuffer needs new"); INT_(n, ARG(0)); if (n < 0 || n > MAX_BUF) return RANGE_ERR("Invalid array buffer length"); JObj *b = buf_new(rt, (u32)n); return mk_obj(b); }
F(abuf_op) { UNUSED; if (magic == 2) return mk_bool(is_cls(ARG(0), O_TYPED) || is_cls(ARG(0), O_DVIEW)); if (!is_cls(self, O_ABUF)) return TYPE_ERR("Not an ArrayBuffer"); JObj *b = OBJ(self); if (!magic) return mk_num(b->h.x); INT_(s, ARG(0)); double e = b->h.x, n = e; if (!is_undef(ARG(1))) { INT_(q, argv[1]); e = q; } s = s < 0 ? fmax(0, n + s) : fmin(s, n); e = e < 0 ? fmax(0, n + e) : fmin(e, n); if (e < s) e = s; JObj *r = buf_new(rt, (u32)(e - s)); memcpy(r->u, (u8 *)b->u + (u32)s, (size_t)(e - s)); return mk_obj(r); }
static JObj *ta_new(RT *rt, int t, JObj *buf, u32 off, u32 n) { JObj *o = new_obj(rt, O_TYPED, rt->proto[PR_TYPED0 + t]); o->v = mk_obj(buf); o->alen = n; o->u = (void *)(uintptr_t)off; o->u2 = (void *)(uintptr_t)t; return o; }
F(ta_ctor)
{
    UNUSED;
    JV a = ARG(0), nt = rt->newt;
    int sz = ta_size[magic];
    JObj *o;
    if (!is_obj(nt)) return TYPE_ERR("A typed array needs new");
    if (is_cls(a, O_ABUF)) {
        INT_(off, ARG(1));
        JObj *b = OBJ(a);
        double n;
        if (off < 0 || off > b->h.x || fmod(off, sz) != 0) return RANGE_ERR("The offset is out of bounds");
        if (is_undef(ARG(2))) { n = floor((b->h.x - off) / sz); } else { INT_(q, argv[2]); n = q; }
        if (n < 0 || off + n * sz > b->h.x) return RANGE_ERR("Invalid typed array length");
        o = ta_new(rt, magic, b, (u32)off, (u32)n);
    } else if (is_obj(a)) {
        JObj *l;
        if (is_cls(a, O_TYPED)) { u32 n = typed_len(OBJ(a)); o = ta_new(rt, magic, buf_new(rt, n * (u32)sz), 0, n); for (u32 i = 0; i < n; i++) { JV v; if (typed_get(OBJ(a), i, &v)) CHECK(typed_set(rt, o, i, v)); } goto end; }
        JV f = get_c(rt, get_c(rt, mk_obj(rt->global), "Array"), "from"), q = js_call(rt, f, UNDEF, 1, &a);
        CHECK(q);
        l = OBJ(q);
        if ((u64)l->alen * (u64)sz > MAX_BUF) return RANGE_ERR("Invalid typed array length");
        o = ta_new(rt, magic, buf_new(rt, l->alen * (u32)sz), 0, l->alen);
        for (u32 i = 0; i < l->alen; i++) CHECK(typed_set(rt, o, i, get_idx(rt, q, i)));
    } else {
        INT_(n, a);
        if (n < 0 || n * sz > MAX_BUF) return RANGE_ERR("Invalid typed array length");
        o = ta_new(rt, magic, buf_new(rt, (u32)n * (u32)sz), 0, (u32)n);
    }
end:
    o->proto = proto_for(rt, nt, PR_TYPED0 + magic);
    return mk_obj(o);
}
F(ta_get_) { UNUSED; if (!is_cls(self, O_TYPED) && !is_cls(self, O_DVIEW)) return magic == 4 ? UNDEF : TYPE_ERR("Not a typed array"); JObj *o = OBJ(self); int t = (int)(uintptr_t)o->u2; static const char *const nm[] = { "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array", "Uint32Array", "Float32Array", "Float64Array" }; switch (magic) { case 0: return mk_num(o->alen); case 1: return mk_num(CLS(o) == O_DVIEW ? o->alen : o->alen * ta_size[t]); case 2: return mk_num((double)(uintptr_t)o->u); case 3: return o->v; } return CLS(o) == O_TYPED ? str_c(rt, nm[t]) : UNDEF; }
F(ta_set_)
{
    UNUSED;
    if (!is_cls(self, O_TYPED)) return TYPE_ERR("Not a typed array");
    JObj *o = OBJ(self);
    INT_(off, ARG(1));
    if (!is_obj(ARG(0))) return UNDEF;
    JV lv = get_key(rt, argv[0], rt->atom[A_length]);
    CHECK(lv);
    INT_(n, lv);
    if (off < 0 || off + n > o->alen) return RANGE_ERR("The offset is out of bounds");
    if (is_cls(argv[0], O_TYPED) && OBJ(argv[0])->v == o->v) { JObj *t = new_array(rt, 0); for (u32 i = 0; i < (u32)n; i++) arr_push(rt, t, get_idx(rt, argv[0], i)); for (u32 i = 0; i < (u32)n; i++) CHECK(typed_set(rt, o, (u32)off + i, t->arr[i])); return UNDEF; }
    for (u32 i = 0; i < (u32)n; i++) { JV v = get_idx(rt, argv[0], i); CHECK(v); CHECK(typed_set(rt, o, (u32)off + i, v)); }
    return UNDEF;
}
F(ta_slice)                                                    /* 0 subarray, 1 slice */
{
    UNUSED;
    if (!is_cls(self, O_TYPED)) return TYPE_ERR("Not a typed array");
    JObj *o = OBJ(self);
    int t = (int)(uintptr_t)o->u2, sz = ta_size[t];
    double n = o->alen, e = n;
    INT_(s, ARG(0));
    if (!is_undef(ARG(1))) { INT_(q, argv[1]); e = q; }
    s = s < 0 ? fmax(0, n + s) : fmin(s, n); e = e < 0 ? fmax(0, n + e) : fmin(e, n);
    u32 l = e > s ? (u32)(e - s) : 0;
    if (!magic) { JObj *r = ta_new(rt, t, OBJ(o->v), (u32)((double)(uintptr_t)o->u + s * sz), l); return mk_obj(r); }
    JObj *r = ta_new(rt, t, buf_new(rt, l * (u32)sz), 0, l);
    if (l && ta_at(o, (u32)s + l - 1)) memcpy(OBJ(r->v)->u, ta_at(o, (u32)s), (size_t)l * (size_t)sz);
    return mk_obj(r);
}
F(ta_map)                                                      /* the array methods that give a new typed array: 0 map, 1 filter */
{
    UNUSED;
    if (!is_cls(self, O_TYPED)) return TYPE_ERR("Not a typed array");
    JV f = get_key(rt, mk_obj(rt->proto[PR_ARRAY]), intern_c(rt, magic ? "filter" : "map")), r = js_call(rt, f, self, argc, argv);
    CHECK(r);
    JObj *o = ta_new(rt, (int)(uintptr_t)OBJ(self)->u2, buf_new(rt, OBJ(r)->alen * (u32)ta_size[(uintptr_t)OBJ(self)->u2]), 0, OBJ(r)->alen);
    for (u32 i = 0; i < o->alen; i++) CHECK(typed_set(rt, o, i, get_idx(rt, r, i)));
    return mk_obj(o);
}
F(ta_sort) { UNUSED; if (!is_cls(self, O_TYPED)) return TYPE_ERR("Not a typed array"); JV g = get_c(rt, get_c(rt, mk_obj(rt->global), "Array"), "from"), a = js_call(rt, g, UNDEF, 1, &self); CHECK(a); JObj *l = OBJ(a); if (is_callable(ARG(0))) { JV s = js_call(rt, get_c(rt, a, "sort"), a, 1, argv); CHECK(s); } else for (u32 gap = l->alen / 2; gap; gap /= 2) for (u32 i = gap; i < l->alen; i++) { double v = num_of(l->arr[i]); u32 k = i; while (k >= gap && num_of(l->arr[k - gap]) > v) { l->arr[k] = l->arr[k - gap]; k -= gap; } l->arr[k] = mk_num(v); } for (u32 i = 0; i < l->alen; i++) CHECK(typed_set(rt, OBJ(self), i, l->arr[i])); return self; }
F(ta_from) { UNUSED; JV src = ARG(0); if (magic) { JObj *l = new_array(rt, argc); for (int i = 0; i < argc; i++) arr_push(rt, l, argv[i]); src = mk_obj(l); } else { JV g = get_c(rt, get_c(rt, mk_obj(rt->global), "Array"), "from"); src = js_call(rt, g, UNDEF, argc, argv); CHECK(src); } return js_new(rt, self, 1, &src, self); }
F(dv_ctor) { UNUSED; if (!is_cls(ARG(0), O_ABUF) || !is_obj(rt->newt)) return TYPE_ERR("DataView needs an ArrayBuffer"); INT_(off, ARG(1)); JObj *b = OBJ(argv[0]); double n = b->h.x - off; if (!is_undef(ARG(2))) { INT_(q, argv[2]); n = q; } if (off < 0 || n < 0 || off + n > b->h.x) return RANGE_ERR("The offset is out of bounds"); JObj *o = new_obj(rt, O_DVIEW, rt->proto[PR_DVIEW]); o->v = argv[0]; o->alen = (u32)n; o->u = (void *)(uintptr_t)(u32)off; return mk_obj(o); }
F(dv_op)                                                       /* magic: type | 16 set */
{
    UNUSED;
    if (!is_cls(self, O_DVIEW)) return TYPE_ERR("Not a DataView");
    JObj *o = OBJ(self), *b = OBJ(o->v);
    int t = magic & 15, sz = ta_size[t], le = to_bool(rt, magic & 16 ? ARG(2) : ARG(1));
    INT_(i, ARG(0));
    double d = 0;
    if (magic & 16) { DBL(q, ARG(1)); d = q; }
    double at = i + (double)(uintptr_t)o->u;
    if (i < 0 || i + sz > o->alen || at + sz > b->h.x) return RANGE_ERR("The offset is out of bounds");
    u8 *p = (u8 *)b->u + (u32)at, x[8];
    if (magic & 16) { ta_write(x, t, d); for (int k = 0; k < sz; k++) p[k] = x[le ? k : sz - 1 - k]; return UNDEF; }
    for (int k = 0; k < sz; k++) x[k] = p[le ? k : sz - 1 - k];
    return ta_read(x, t);
}
/* TextEncoder, TextDecoder */
F(text_codec)
{
    UNUSED;
    if (magic == 0) { JV s = to_str(rt, is_undef(ARG(0)) ? rt->atom[A_empty] : argv[0]); CHECK(s); int n; char *u = to_u8(rt, s, &n); JObj *b = buf_new(rt, (u32)n); memcpy(b->u, u, (size_t)n); wf(rt->m, u); return mk_obj(ta_new(rt, TA_U8, b, 0, (u32)n)); }
    JV a = ARG(0);
    if (is_undef(a)) return rt->atom[A_empty];
    const u8 *p; u32 n;
    if (is_cls(a, O_ABUF)) { p = OBJ(a)->u; n = OBJ(a)->h.x; }
    else if (is_cls(a, O_TYPED)) { JObj *o = OBJ(a); n = o->alen * ta_size[(uintptr_t)o->u2]; p = n ? ta_at(o, 0) : (const u8 *)""; if (!p || (n && !ta_at(o, o->alen - 1))) return rt->atom[A_empty]; }
    else return TYPE_ERR("The argument must be a buffer");
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) { p += 3; n -= 3; }
    return str_u8(rt, (const char *)p, (int)n);
}

/* ==== Reflect, Proxy =================================================================================================== */
F(reflect)
{
    UNUSED;
    JV t = ARG(0), k = UNDEF, v; int fl;
    if (!is_obj(t)) return TYPE_ERR("Reflect needs an object");
    if (magic < 5) { k = to_key(rt, ARG(1)); CHECK(k); }
    switch (magic) {
    case 0: return get_from(rt, OBJ(t), k, argc > 2 ? argv[2] : t);
    case 1: { JV r = set_key(rt, t, k, ARG(2), 1); if (is_exc(r)) { if (rt->killed) return EXC; rt->exc = UNDEF; return JFALSE; } return JTRUE; }
    case 2: { int h = has_key(rt, OBJ(t), k); return h < 0 ? EXC : mk_bool(h); }
    case 3: { int h = delete_key(rt, OBJ(t), k); return h < 0 ? EXC : mk_bool(h); }
    case 4: { JV f = get_c(rt, get_c(rt, mk_obj(rt->global), "Object"), "defineProperty"), a[3] = { t, k, ARG(2) }, r = js_call(rt, f, UNDEF, 3, a); if (is_exc(r)) { if (rt->killed) return EXC; rt->exc = UNDEF; return JFALSE; } return JTRUE; }
    case 5: { JObj *l = own_keys(rt, OBJ(t), 3); return l ? mk_obj(l) : EXC; }
    case 6: { JV f = get_c(rt, mk_obj(rt->proto[PR_FUNCTION]), "apply"), a[2] = { ARG(1), ARG(2) }; return js_call(rt, f, t, 2, a); }
    case 7: { JObj *l = new_array(rt, 0); JV n = is_obj(ARG(1)) ? get_c(rt, argv[1], "length") : UNDEF; int cnt = is_num(n) ? (int)fmin(num_of(n), 100000) : 0; for (int i = 0; i < cnt; i++) { v = get_idx(rt, argv[1], (u32)i); CHECK(v); arr_push(rt, l, v); } JV r = js_new(rt, t, (int)l->alen, l->arr, argc > 2 ? argv[2] : t); KEEP(l); return r; }
    }
    (void)fl; (void)v;
    return UNDEF;
}
F(proxy_ctor)
{
    UNUSED;
    if (magic == 1) { JObj *p = OBJ(self); p->arr[0] = p->arr[1] = JNULL; return UNDEF; }
    if (!is_obj(ARG(0)) || !is_obj(ARG(1))) return TYPE_ERR("A proxy needs a target and a handler");
    if (magic == 0 && !is_obj(rt->newt)) return TYPE_ERR("Proxy needs new");
    JObj *o = new_obj(rt, O_PROXY, NULL), *t = new_array(rt, 2);
    arr_push(rt, t, argv[0]); arr_push(rt, t, argv[1]);
    o->arr = t->arr; o->alen = t->alen; o->acap = t->acap; t->arr = NULL; t->alen = t->acap = 0;
    o->h.x = is_callable(argv[0]);
    if (magic == 2) { JObj *r = new_plain(rt); def(rt, r, "proxy", mk_obj(o), PF_ALL); def(rt, r, "revoke", bound(rt, proxy_ctor, 1, mk_obj(o), UNDEF, 0), PF_ALL); return mk_obj(r); }
    return mk_obj(o);
}

/* ==== for the collector ================================================================================================== */
void lib_mark(RT *rt, JObj *o)
{
    switch (CLS(o)) {
    case O_MAP: case O_SET: case O_WMAP: case O_WSET: { Map *m = o->u; if (m) for (int i = 0; i < 2 * m->n; i++) gc_push(rt, m->kv[i]); break; }
    case O_REGEX: if (o->u2) gc_push(rt, mk_str((JStr *)o->u2)); break;
    case O_NODE: case O_DATASET: case O_STYLE: case O_CLASSLIST: if (o->u && rt->mark_node) rt->mark_node(rt, o->u); break;
    }
}
void lib_finalize(RT *rt, JObj *o)
{
    switch (CLS(o)) {
    case O_MAP: case O_SET: case O_WMAP: case O_WSET: { Map *m = o->u; if (m) { wf(rt->m, m->kv); wf(rt->m, m->hash); wf(rt->m, m); } break; }
    case O_REGEX: re_free(rt, o->u); break;
    case O_ABUF: wf(rt->m, o->u); break;
    }
}
void lib2_init(RT *rt)
{
    JObj **P_ = rt->proto, *g = rt->global, *c;
    static const char *const mn[] = { "Map", "Set", "WeakMap", "WeakSet" };
    static const int mp[] = { PR_MAP, PR_SET, PR_WMAP, PR_WSET };
    for (int i = 0; i < 4; i++) {
        JObj *p = P_[mp[i]];
        js_ctor(rt, mn[i], map_ctor, 0, i, p);
        def_fn(rt, p, "has", map_op, 1, i | 3 << 4); def_fn(rt, p, "delete", map_op, 1, i | 4 << 4);
        if (i & 1) def_fn(rt, p, "add", map_op, 1, i | 2 << 4); else { def_fn(rt, p, "get", map_op, 1, i); def_fn(rt, p, "set", map_op, 2, i | 1 << 4); }
        def_sym(rt, p, Y_toStringTag, str_c(rt, mn[i]), PF_C);
        if (i > 1) continue;
        def_fn(rt, p, "clear", map_op, 0, i | 5 << 4); def_acc(rt, p, "size", map_op, NULL, i | 6 << 4); def_fn(rt, p, "forEach", map_foreach, 1, i);
        def_fn(rt, p, "values", map_iter, 0, i); def_fn(rt, p, "keys", map_iter, 0, i | 1 << 4); def_fn(rt, p, "entries", map_iter, 0, i | 2 << 4);
        def_sym(rt, p, Y_iterator, get_c(rt, mk_obj(p), i ? "values" : "entries"), PF_W | PF_C);
    }
    FNS(P_[PR_SET], { "union", set_algebra, 1, 0 }, { "intersection", set_algebra, 1, 1 }, { "difference", set_algebra, 1, 2 }, { "isSubsetOf", set_algebra, 1, 3 }, { "isSupersetOf", set_algebra, 1, 4 }, { "isDisjointFrom", set_algebra, 1, 5 }, { "symmetricDifference", set_algebra, 1, 6 });
    JObj *mi = new_obj(rt, O_OBJECT, P_[PR_ITER]);
    def_fn(rt, mi, "next", mapiter_next, 0, 0);
    def(rt, g, "\001mi", mk_obj(mi), 0);
    JObj *wr_ = new_plain(rt);
    js_ctor(rt, "WeakRef", weakref, 1, 0, wr_); def_fn(rt, wr_, "deref", weakref, 0, 1);
    JObj *fr = new_plain(rt);
    js_ctor(rt, "FinalizationRegistry", weakref, 1, 0, fr); def_fn(rt, fr, "register", noop, 2, 0); def_fn(rt, fr, "unregister", noop, 1, 0);
    FNS(P_[PR_GEN], { "next", gen_op, 1, 0 }, { "throw", gen_op, 1, 1 }, { "return", gen_op, 1, 2 });
    def_sym(rt, P_[PR_GEN], Y_toStringTag, str_c(rt, "Generator"), PF_C);
    FNS(P_[PR_ASYNCGEN], { "next", agen_op, 1, 0 }, { "throw", agen_op, 1, 1 }, { "return", agen_op, 1, 2 });
    def_sym(rt, P_[PR_ASYNCGEN], Y_asyncIterator, mk_obj(new_fn(rt, "[Symbol.asyncIterator]", self_, 0, 0)), PF_W | PF_C);
    def_sym(rt, P_[PR_ASYNCGEN], Y_toStringTag, str_c(rt, "AsyncGenerator"), PF_C);

    c = js_ctor(rt, "Promise", promise_ctor, 1, 0, P_[PR_PROMISE]);
    FNS(P_[PR_PROMISE], { "then", promise_then_, 2, 0 }, { "catch", promise_then_, 1, 1 }, { "finally", promise_finally, 1, 0 });
    FNS(c, { "resolve", promise_static, 1, 0 }, { "reject", promise_static, 1, 1 }, { "all", promise_all, 1, 0 }, { "allSettled", promise_all, 1, 1 }, { "any", promise_all, 1, 2 }, { "race", promise_all, 1, 3 }, { "withResolvers", promise_with, 0, 0 });
    def_sym(rt, P_[PR_PROMISE], Y_toStringTag, str_c(rt, "Promise"), PF_C);
    def_fn(rt, g, "queueMicrotask", g_microtask, 1, 0);

    c = js_ctor(rt, "ArrayBuffer", abuf_ctor, 1, 0, P_[PR_ABUF]);
    def_acc(rt, P_[PR_ABUF], "byteLength", abuf_op, NULL, 0); def_fn(rt, P_[PR_ABUF], "slice", abuf_op, 2, 1); def_fn(rt, c, "isView", abuf_op, 1, 2);
    static const char *const tn[] = { "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array", "Uint32Array", "Float32Array", "Float64Array" };
    JObj *tp = P_[PR_TYPED], *ap = P_[PR_ARRAY];
    static const char *const same[] = { "forEach", "some", "every", "find", "findIndex", "findLast", "findLastIndex", "reduce", "reduceRight", "indexOf", "lastIndexOf", "includes", "join", "fill", "at", "reverse", "values", "keys", "entries", "copyWithin" };
    for (int i = 0; i < COUNT(same); i++) def(rt, tp, same[i], get_c(rt, mk_obj(ap), same[i]), PF_W | PF_C);
    def_sym(rt, tp, Y_iterator, get_c(rt, mk_obj(ap), "values"), PF_W | PF_C);
    FNS(tp, { "set", ta_set_, 1, 0 }, { "subarray", ta_slice, 2, 0 }, { "slice", ta_slice, 2, 1 }, { "map", ta_map, 1, 0 }, { "filter", ta_map, 1, 1 }, { "sort", ta_sort, 1, 0 });
    def_fn(rt, tp, "toString", NULL, 0, 0); def(rt, tp, "toString", get_c(rt, mk_obj(ap), "toString"), PF_W | PF_C);
    static const char *const ga[] = { "length", "byteLength", "byteOffset", "buffer" };
    for (int i = 0; i < 4; i++) { def_acc(rt, tp, ga[i], ta_get_, NULL, i); if (i) def_acc(rt, P_[PR_DVIEW], ga[i], ta_get_, NULL, i); }
    { JV get = mk_obj(new_fn(rt, "get [Symbol.toStringTag]", ta_get_, 0, 4)); def_sym(rt, tp, Y_toStringTag, mk_obj(new_pair(rt, get, UNDEF)), PF_C | PF_ACC); }
    for (int i = 0; i < 9; i++) { c = js_ctor(rt, tn[i], ta_ctor, 3, i, P_[PR_TYPED0 + i]); def(rt, c, "BYTES_PER_ELEMENT", mk_num(ta_size[i]), 0); def(rt, P_[PR_TYPED0 + i], "BYTES_PER_ELEMENT", mk_num(ta_size[i]), 0); def_fn(rt, c, "from", ta_from, 1, 0); def_fn(rt, c, "of", ta_from, 0, 1); }
    js_ctor(rt, "DataView", dv_ctor, 1, 0, P_[PR_DVIEW]);
    static const struct { const char *g, *s; int t; } dv[] = { { "getInt8", "setInt8", TA_I8 }, { "getUint8", "setUint8", TA_U8 }, { "getInt16", "setInt16", TA_I16 }, { "getUint16", "setUint16", TA_U16 }, { "getInt32", "setInt32", TA_I32 }, { "getUint32", "setUint32", TA_U32 }, { "getFloat32", "setFloat32", TA_F32 }, { "getFloat64", "setFloat64", TA_F64 } };
    for (int i = 0; i < COUNT(dv); i++) { def_fn(rt, P_[PR_DVIEW], dv[i].g, dv_op, 1, dv[i].t); def_fn(rt, P_[PR_DVIEW], dv[i].s, dv_op, 2, dv[i].t | 16); }
    JObj *te = new_plain(rt), *td = new_plain(rt);
    js_ctor(rt, "TextEncoder", weakref, 0, 0, te); def_fn(rt, te, "encode", text_codec, 1, 0);
    js_ctor(rt, "TextDecoder", weakref, 0, 0, td); def_fn(rt, td, "decode", text_codec, 1, 1);

    JObj *r = new_plain(rt);
    def(rt, g, "Reflect", mk_obj(r), PF_W | PF_C);
    FNS(r, { "get", reflect, 2, 0 }, { "set", reflect, 3, 1 }, { "has", reflect, 2, 2 }, { "deleteProperty", reflect, 2, 3 }, { "defineProperty", reflect, 3, 4 }, { "ownKeys", reflect, 1, 5 }, { "apply", reflect, 3, 6 }, { "construct", reflect, 2, 7 });
    JV o = get_c(rt, mk_obj(g), "Object");
    static const char *const ob[] = { "getPrototypeOf", "setPrototypeOf", "getOwnPropertyDescriptor", "isExtensible", "preventExtensions" };
    for (int i = 0; i < COUNT(ob); i++) def(rt, r, ob[i], get_c(rt, o, ob[i]), PF_W | PF_C);
    c = js_ctor(rt, "Proxy", proxy_ctor, 2, 0, NULL);
    def_fn(rt, c, "revocable", proxy_ctor, 2, 2);
}
