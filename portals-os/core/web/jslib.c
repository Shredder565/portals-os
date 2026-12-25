/*
 * jslib.c - the standard library, first part: Object, Function, Array, String,
 * Number, Boolean, Symbol, Math, Date, RegExp, Error, JSON and the global
 * functions. Second part: jslib2.c.
 */
#include "js.h"

#define F(n) static JV n(RT *rt, JV self, int argc, JV *argv, int magic)
#define UNUSED (void)rt; (void)self; (void)argc; (void)argv; (void)magic
#define OBJARG(o, v) JObj *o = to_obj(rt, v); if (!o) return EXC
#define DBL(d, v) double d; { int ok_; d = to_num(rt, v, &ok_); if (!ok_) return EXC; }
#define INT_(d, v) double d; { int ok_; d = to_int(rt, v, &ok_); if (!ok_) return EXC; }
#define SARG(s, v) JStr *s; { JV t_ = to_str(rt, v); CHECK(t_); s = flat(rt, STR(t_)); }
#define NEED_FN(f) if (!is_callable(f)) return TYPE_ERR("The argument is not a function")

static double len_of(RT *rt, JObj *o, int *ok)
{
    *ok = 1;
    if (CLS(o) == O_ARRAY) return o->alen;
    JV l = get_from(rt, o, rt->atom[A_length], mk_obj(o));
    if (is_exc(l)) { *ok = 0; return 0; }
    double d = to_int(rt, l, ok);
    return d < 0 ? 0 : d > 9007199254740991.0 ? 9007199254740991.0 : d;
}
static u32 rel(double d, u32 n) { return d < 0 ? (d + n < 0 ? 0 : (u32)(d + n)) : d > n ? n : (u32)d; }

/* ==== Object ============================================================================ */
F(obj_ctor) { UNUSED; if (is_obj(rt->newt) && rt->newt != get_c(rt, mk_obj(rt->global), "Object")) return mk_obj(new_obj(rt, O_OBJECT, proto_for(rt, rt->newt, PR_OBJECT))); if (is_nullish(ARG(0))) return mk_obj(new_plain(rt)); JObj *o = to_obj(rt, argv[0]); return o ? mk_obj(o) : EXC; }
F(obj_keys)                                                  /* 0 keys, 1 values, 2 entries */
{
    UNUSED;
    OBJARG(o, ARG(0));
    JObj *k = own_keys(rt, o, 5);
    if (!k) return EXC;
    if (!magic) return mk_obj(k);
    JObj *r = new_array(rt, (int)k->alen);
    for (u32 i = 0; i < k->alen; i++) { JV v = get_from(rt, o, k->arr[i], mk_obj(o)); CHECK(v); if (magic == 2) { JObj *e = new_array(rt, 2); arr_push(rt, e, k->arr[i]); arr_push(rt, e, v); v = mk_obj(e); } arr_push(rt, r, v); }
    return mk_obj(r);
}
F(obj_assign)
{
    UNUSED;
    OBJARG(t, ARG(0));
    for (int i = 1; i < argc; i++) {
        if (is_nullish(argv[i])) continue;
        OBJARG(s, argv[i]);
        JObj *k = own_keys(rt, s, 7);
        if (!k) return EXC;
        for (u32 q = 0; q < k->alen; q++) { JV v = get_from(rt, s, k->arr[q], mk_obj(s)); CHECK(v); CHECK(set_key(rt, mk_obj(t), k->arr[q], v, 1)); }
    }
    return mk_obj(t);
}
static int from_desc(RT *rt, JV d, JV *v, int *fl, int *has)  /* has: 1 value, 2 w, 4 e, 8 c, 16 get, 32 set */
{
    if (!is_obj(d)) { TYPE_ERR("A property description must be an object"); return 0; }
    JObj *o = OBJ(d);
    static const int at[] = { A_value, A_writable, A_enumerable, A_configurable, A_get, A_set };
    JV x[6];
    *has = 0; *fl = 0;
    for (int i = 0; i < 6; i++) { x[i] = UNDEF; int h = has_key(rt, o, rt->atom[at[i]]); if (h < 0) return 0; if (h) { *has |= 1 << i; x[i] = get_from(rt, o, rt->atom[at[i]], d); if (is_exc(x[i])) return 0; } }
    *fl = (to_bool(rt, x[1]) ? PF_W : 0) | (to_bool(rt, x[2]) ? PF_E : 0) | (to_bool(rt, x[3]) ? PF_C : 0);
    if (*has & 48) {
        if (*has & 3) { TYPE_ERR("A property cannot have both accessors and a value"); return 0; }
        if ((!is_undef(x[4]) && !is_callable(x[4])) || (!is_undef(x[5]) && !is_callable(x[5]))) { TYPE_ERR("A getter or setter must be a function"); return 0; }
        *fl = (*fl & ~PF_W) | PF_ACC; *v = mk_obj(new_pair(rt, x[4], x[5]));
    } else *v = x[0];
    return 1;
}
static int define(RT *rt, JObj *o, JV key, JV desc)
{
    JV v, old;
    int fl, has, ofl;
    if (!from_desc(rt, desc, &v, &fl, &has)) return 0;
    int h = has_own(rt, o, key, &old, &ofl);
    if (h < 0) return 0;
    if (h) {                                               /* what is not named stays as it was */
        if (!(has & 4)) fl = (fl & ~PF_E) | (ofl & PF_E);
        if (!(has & 8)) fl = (fl & ~PF_C) | (ofl & PF_C);
        if (fl & PF_ACC) { if (ofl & PF_ACC) { if (!(has & 16)) OBJ(v)->arr[0] = OBJ(old)->arr[0]; if (!(has & 32)) OBJ(v)->arr[1] = OBJ(old)->arr[1]; } }
        else if (!(has & 3) && ofl & PF_ACC) { fl |= PF_ACC; v = old; }
        else if (!(ofl & PF_ACC)) { if (!(has & 2)) fl |= ofl & PF_W; if (!(has & 1)) v = old; }
    }
    return define_own(rt, o, key, v, fl);
}
F(obj_define) { UNUSED; if (!is_obj(ARG(0))) return TYPE_ERR("Object.defineProperty called on a non-object"); JV k = to_key(rt, ARG(1)); CHECK(k); return define(rt, OBJ(argv[0]), k, ARG(2)) ? argv[0] : EXC; }
F(obj_defines) { UNUSED; if (!is_obj(ARG(0))) return TYPE_ERR("Object.defineProperties called on a non-object"); OBJARG(d, ARG(1)); JObj *k = own_keys(rt, d, 7); if (!k) return EXC; for (u32 i = 0; i < k->alen; i++) { JV v = get_from(rt, d, k->arr[i], mk_obj(d)); CHECK(v); if (!define(rt, OBJ(argv[0]), k->arr[i], v)) return EXC; } return argv[0]; }
F(obj_create) { UNUSED; if (!is_obj(ARG(0)) && ARG(0) != JNULL) return TYPE_ERR("The prototype must be an object or null"); JObj *o = new_obj(rt, O_OBJECT, is_obj(argv[0]) ? OBJ(argv[0]) : NULL); if (is_undef(ARG(1))) return mk_obj(o); JV a[2] = { mk_obj(o), argv[1] }; return obj_defines(rt, UNDEF, 2, a, 0); }
static JV mk_desc(RT *rt, JV v, int fl)
{
    JObj *d = new_plain(rt);
    if (fl & PF_ACC) { def(rt, d, "get", OBJ(v)->arr[0], PF_ALL); def(rt, d, "set", OBJ(v)->arr[1], PF_ALL); } else { def(rt, d, "value", v, PF_ALL); def(rt, d, "writable", mk_bool(fl & PF_W), PF_ALL); }
    def(rt, d, "enumerable", mk_bool(fl & PF_E), PF_ALL); def(rt, d, "configurable", mk_bool(fl & PF_C), PF_ALL);
    return mk_obj(d);
}
F(obj_getdesc)
{
    UNUSED;
    OBJARG(o, ARG(0));
    JV v; int fl;
    if (magic) { JObj *k = own_keys(rt, o, 3), *r = new_plain(rt); if (!k) return EXC; for (u32 i = 0; i < k->alen; i++) { int h = has_own(rt, o, k->arr[i], &v, &fl); if (h < 0) return EXC; if (h && !define_own(rt, r, k->arr[i], mk_desc(rt, v, fl), PF_ALL)) return EXC; } return mk_obj(r); }
    JV k = to_key(rt, ARG(1)); CHECK(k);
    int h = has_own(rt, o, k, &v, &fl);
    return h < 0 ? EXC : h ? mk_desc(rt, v, fl) : UNDEF;
}
F(obj_names) { UNUSED; OBJARG(o, ARG(0)); JObj *k = own_keys(rt, o, magic); return k ? mk_obj(k) : EXC; }
static JV get_proto(RT *rt, JObj *o)
{
    if (CLS(o) == O_PROXY) { JV h = o->arr[1], f = is_obj(h) ? get_key(rt, h, rt->atom[A_getPrototypeOf]) : UNDEF; CHECK(f); if (is_callable(f)) return js_call(rt, f, h, 1, &o->arr[0]); if (!is_obj(o->arr[0])) return TYPE_ERR("The proxy has been revoked"); return get_proto(rt, OBJ(o->arr[0])); }
    return o->proto ? mk_obj(o->proto) : JNULL;
}
static int set_proto(RT *rt, JObj *o, JV p)
{
    JObj *n = is_obj(p) ? OBJ(p) : NULL;
    if (o->proto == n) return 1;
    if (o->h.b & OF_NOEXT) { TYPE_ERR("The object is not extensible"); return 0; }
    for (JObj *q = n; q; q = q->proto) if (q == o) { TYPE_ERR("Cyclic prototype"); return 0; }
    o->proto = n;
    return 1;
}
F(obj_getproto) { UNUSED; OBJARG(o, magic ? self : ARG(0)); return get_proto(rt, o); }
F(obj_setproto) { UNUSED; JV t = magic ? self : ARG(0), p = magic ? ARG(0) : ARG(1); if (!is_obj(p) && p != JNULL) { if (magic) return UNDEF; return TYPE_ERR("The prototype must be an object or null"); } if (is_obj(t) && !set_proto(rt, OBJ(t), p)) return EXC; return magic ? UNDEF : t; }
F(obj_freeze)                                                /* 0 freeze, 1 seal, 2 preventExtensions */
{
    UNUSED;
    if (!is_obj(ARG(0))) return ARG(0);
    JObj *o = OBJ(argv[0]);
    o->h.b |= OF_NOEXT | (magic == 0 ? OF_FROZEN : 0);
    if (o->h.b & OF_LAZY) find_own(rt, o, rt->atom[A_name]);
    if (magic < 2) for (u32 i = 0; i < o->np; i++) { o->props[i].fl &= ~(u32)PF_C; if (!magic && !(o->props[i].fl & PF_ACC)) o->props[i].fl &= ~(u32)PF_W; }
    return argv[0];
}
F(obj_isfrozen) { UNUSED; if (!is_obj(ARG(0))) return mk_bool(magic != 2); JObj *o = OBJ(argv[0]); if (magic == 2) return mk_bool(!(o->h.b & OF_NOEXT)); if (!(o->h.b & OF_NOEXT)) return JFALSE; if (o->alen && !(o->h.b & OF_FROZEN) && CLS(o) == O_ARRAY) return JFALSE; for (u32 i = 0; i < o->np; i++) if (o->props[i].key && (o->props[i].fl & PF_C || (!magic && o->props[i].fl & PF_W && !(o->props[i].fl & PF_ACC)))) return JFALSE; return JTRUE; }
F(obj_is) { UNUSED; JV a = ARG(0), b = ARG(1); if (is_num(a) && is_num(b)) return mk_bool(a == b); return mk_bool(strict_eq(rt, a, b)); }
F(obj_fromentries)
{
    UNUSED;
    JObj *o = new_plain(rt);
    JV next, it = js_get_iter(rt, ARG(0), &next);
    CHECK(it);
    for (int done;;) { JV e = js_iter_next(rt, it, next, &done); CHECK(e); if (done) break; if (!is_obj(e)) return TYPE_ERR("An entry is not an object"); JV k = get_idx(rt, e, 0), v; CHECK(k); v = get_idx(rt, e, 1); CHECK(v); k = to_key(rt, k); CHECK(k); if (!define_own(rt, o, k, v, PF_ALL)) return EXC; }
    return mk_obj(o);
}
F(obj_groupby)
{
    UNUSED;
    JObj *o = new_obj(rt, O_OBJECT, NULL);
    JV next, it = js_get_iter(rt, ARG(0), &next), f = ARG(1);
    CHECK(it);
    NEED_FN(f);
    for (int done, i = 0;; i++) { JV a[2] = { js_iter_next(rt, it, next, &done), mk_num(i) }; CHECK(a[0]); if (done) break; JV k = js_call(rt, f, UNDEF, 2, a); CHECK(k); k = to_key(rt, k); CHECK(k); JV l = get_from(rt, o, k, mk_obj(o)); if (!is_obj(l)) { l = mk_obj(new_array(rt, 0)); if (!define_own(rt, o, k, l, PF_ALL)) return EXC; } arr_push(rt, OBJ(l), a[0]); }
    return mk_obj(o);
}
F(obj_hasown) { UNUSED; JV t = magic ? ARG(0) : self, k = to_key(rt, magic ? ARG(1) : ARG(0)), v; int fl; CHECK(k); OBJARG(o, t); int h = has_own(rt, o, k, &v, &fl); return h < 0 ? EXC : mk_bool(h && (magic != 2 || fl & PF_E)); }
F(obj_propenum) { UNUSED; JV k = to_key(rt, ARG(0)), v; int fl; CHECK(k); OBJARG(o, self); int h = has_own(rt, o, k, &v, &fl); return h < 0 ? EXC : mk_bool(h && fl & PF_E); }
F(obj_isproto) { UNUSED; if (!is_obj(ARG(0)) || !is_obj(self)) return JFALSE; for (JObj *o = OBJ(argv[0])->proto; o; o = o->proto) if (o == OBJ(self)) return JTRUE; return JFALSE; }
F(obj_tostring)
{
    UNUSED;
    if (is_undef(self)) return str_c(rt, "[object Undefined]");
    if (self == JNULL) return str_c(rt, "[object Null]");
    OBJARG(o, self);
    JV t = get_from(rt, o, rt->sym[Y_toStringTag], self);
    CHECK(t);
    if (is_str(t)) { JV a = str_cat(rt, str_c(rt, "[object "), t); CHECK(a); return str_cat(rt, a, str_c(rt, "]")); }
    const char *n = "Object";
    switch (CLS(o)) { case O_ARRAY: n = "Array"; break; case O_FUNC: case O_NATIVE: case O_BOUND: n = "Function"; break; case O_ERROR: n = "Error"; break; case O_BOOL: n = "Boolean"; break; case O_NUM: n = "Number"; break; case O_STRING: n = "String"; break; case O_DATE: n = "Date"; break; case O_REGEX: n = "RegExp"; break; case O_ARGS: n = "Arguments"; break; }
    char b[40];
    snprintf(b, sizeof b, "[object %s]", n);
    return str_c(rt, b);
}
F(obj_tolocale) { UNUSED; JV f = get_c(rt, self, "toString"); CHECK(f); return js_call(rt, f, self, 0, NULL); }
F(obj_valueof) { UNUSED; OBJARG(o, self); return mk_obj(o); }
F(obj_defget) { UNUSED; OBJARG(o, self); JV k = to_key(rt, ARG(0)), old; int fl; CHECK(k); NEED_FN(ARG(1)); JV g = UNDEF, s = UNDEF; if (has_own(rt, o, k, &old, &fl) > 0 && fl & PF_ACC) { g = OBJ(old)->arr[0]; s = OBJ(old)->arr[1]; } if (magic) s = argv[1]; else g = argv[1]; return define_own(rt, o, k, mk_obj(new_pair(rt, g, s)), PF_ACC | PF_E | PF_C) ? UNDEF : EXC; }

/* ==== Function ============================================================================== */
F(fn_ctor) { UNUSED; Buf b = { rt->m, NULL, 0, 0 }; for (int i = 0; i + 1 < argc; i++) { char *s = to_u8(rt, argv[i], NULL); if (i) bch(&b, ','); bstr(&b, s); wf(rt->m, s); if (!is_undef(rt->exc)) return EXC; } SARG(body, argc ? argv[argc - 1] : rt->atom[A_empty]); int n; u16 *p = to_utf16(rt->m, bdone(&b), b.n, &n); JV r = js_make_function(rt, p, n, body->s, (int)body->len, "new Function", magic); wf(rt->m, p); wf(rt->m, b.p); return r; }
F(fn_call) { UNUSED; return js_call(rt, self, ARG(0), argc > 1 ? argc - 1 : 0, argv + 1); }
static int list_of(RT *rt, JV v, JObj **o)                    /* an array-like as a dense array */
{
    if (is_nullish(v)) { *o = new_array(rt, 0); return 1; }
    if (!is_obj(v)) { TYPE_ERR("The arguments must be an array"); return 0; }
    int ok;
    double n = len_of(rt, OBJ(v), &ok);
    if (!ok) return 0;
    if (n > 200000) { RANGE_ERR("Too many arguments"); return 0; }
    JObj *a = new_array(rt, (int)n);
    for (u32 i = 0; i < (u32)n; i++) { JV e = get_idx(rt, v, i); if (is_exc(e)) return 0; arr_push(rt, a, e); }
    *o = a;
    return 1;
}
F(fn_apply) { UNUSED; JObj *a; if (!list_of(rt, ARG(1), &a)) return EXC; JV r = js_call(rt, self, ARG(0), (int)a->alen, a->arr); KEEP(a); return r; }
F(fn_bind)
{
    UNUSED;
    NEED_FN(self);
    JObj *o = new_obj(rt, O_BOUND, OBJ(self)->proto);
    JObj *t = new_array(rt, argc + 2);                      /* [target, this, arguments...] */
    arr_push(rt, t, self); arr_push(rt, t, ARG(0));
    for (int i = 1; i < argc; i++) arr_push(rt, t, argv[i]);
    o->arr = t->arr; o->alen = t->alen; o->acap = t->acap; t->arr = NULL; t->alen = t->acap = 0;
    JV n = get_key(rt, self, rt->atom[A_name]), l = get_key(rt, self, rt->atom[A_length]);
    if (is_str(n)) { JV q = str_cat(rt, str_c(rt, "bound "), n); if (is_exc(q)) return EXC; def(rt, o, "name", q, PF_C); }
    def(rt, o, "length", mk_num(is_num(l) ? fmax(0, num_of(l) - (argc > 1 ? argc - 1 : 0)) : 0), PF_C);
    return mk_obj(o);
}
F(fn_tostring)
{
    UNUSED;
    NEED_FN(self);
    JObj *o = OBJ(self);
    if (CLS(o) == O_FUNC) { Fn *f = o->u; if (f->src && f->p1 > f->p0 && f->p1 <= f->src->n) return str_u16(rt, f->src->s + f->p0, f->p1 - f->p0); }
    char b[120];
    snprintf(b, sizeof b, "function %.60s() { [native code] }", CLS(o) == O_NATIVE && o->u2 ? (const char *)o->u2 : "");
    return str_c(rt, b);
}
F(fn_hasinst) { UNUSED; if (!is_callable(self) || !is_obj(ARG(0))) return JFALSE; if (CLS(OBJ(self)) == O_BOUND) return instance_of(rt, argv[0], OBJ(self)->arr[0]); JV p = get_key(rt, self, rt->atom[A_prototype]); CHECK(p); if (!is_obj(p)) return JFALSE; for (JObj *o = OBJ(argv[0])->proto; o; o = o->proto) if (o == OBJ(p)) return JTRUE; return JFALSE; }

/* ==== Array ====================================================================================== */
F(arr_ctor) { UNUSED; JObj *a = new_array(rt, 0); if (is_obj(rt->newt)) a->proto = proto_for(rt, rt->newt, PR_ARRAY); if (argc == 1 && is_num(argv[0])) { double d = num_of(argv[0]); if (d < 0 || d != (u32)d) return RANGE_ERR("Invalid array length"); a->alen = (u32)d; return mk_obj(a); } for (int i = 0; i < argc; i++) arr_push(rt, a, argv[i]); return mk_obj(a); }
F(arr_isarray) { UNUSED; return mk_bool(is_cls(ARG(0), O_ARRAY) || (is_cls(ARG(0), O_PROXY) && is_cls(OBJ(argv[0])->arr[0], O_ARRAY))); }
F(arr_of) { UNUSED; JObj *a = new_array(rt, argc); for (int i = 0; i < argc; i++) arr_push(rt, a, argv[i]); return mk_obj(a); }
F(arr_from)
{
    UNUSED;
    JV src = ARG(0), f = ARG(1);
    JObj *a = new_array(rt, 0);
    if (is_nullish(src)) return TYPE_ERR("Array.from needs an object");
    if (!is_undef(f)) NEED_FN(f);
    JV im = get_key(rt, src, rt->sym[Y_iterator]);
    CHECK(im);
    if (is_callable(im)) {
        JV next, it = js_get_iter(rt, src, &next);
        CHECK(it);
        for (int done, i = 0;; i++) { JV v = js_iter_next(rt, it, next, &done); CHECK(v); if (done) break; if (!is_undef(f)) { JV x[2] = { v, mk_num(i) }; v = js_call(rt, f, ARG(2), 2, x); CHECK(v); } CHECK(arr_push(rt, a, v)); }
        return mk_obj(a);
    }
    OBJARG(o, src);
    int ok;
    double n = len_of(rt, o, &ok);
    if (!ok) return EXC;
    if (n > (1 << 26)) return RANGE_ERR("Invalid array length");
    for (u32 i = 0; i < (u32)n; i++) { JV v = get_idx(rt, mk_obj(o), i); CHECK(v); if (!is_undef(f)) { JV x[2] = { v, mk_num(i) }; v = js_call(rt, f, ARG(2), 2, x); CHECK(v); } CHECK(arr_push(rt, a, v)); }
    return mk_obj(a);
}
#define THISARR OBJARG(o, self); int ok; double len = len_of(rt, o, &ok); if (!ok) return EXC; JV me = mk_obj(o); (void)me
/* holes: present elements only (forEach, map, filter...) */
static int elem(RT *rt, JObj *o, u32 i, JV *v)              /* 1 there, 0 a hole, -1 exception */
{
    if (CLS(o) == O_ARRAY) { if (i < o->alen && i < o->acap && o->arr[i] != EMPTY) { *v = o->arr[i]; return 1; } if (o->proto == rt->proto[PR_ARRAY]) return 0; }
    JV k = idx_key(rt, i);
    int h = has_key(rt, o, k);
    if (h <= 0) return h;
    *v = get_from(rt, o, k, mk_obj(o));
    return is_exc(*v) ? -1 : 1;
}
static int tick(RT *rt) { return --rt->ticks < 0 && js_poll(rt); }
F(arr_push_) { UNUSED; if (is_cls(self, O_ARRAY)) { JObj *a = OBJ(self); if (a->h.b & (OF_FROZEN | OF_NOEXT)) return TYPE_ERR("The array is frozen"); for (int i = 0; i < argc; i++) CHECK(a->alen == a->acap || a->alen > a->acap ? (a->alen > a->acap ? set_idx(rt, a, a->alen, argv[i]) : arr_push(rt, a, argv[i])) : arr_push(rt, a, argv[i])); return mk_num(a->alen); } THISARR; for (int i = 0; i < argc; i++) CHECK(set_elem(rt, me, mk_num(len + i), argv[i], 1)); CHECK(set_key(rt, me, rt->atom[A_length], mk_num(len + argc), 1)); return mk_num(len + argc); }
F(arr_pop) { UNUSED; THISARR; if (len == 0) { CHECK(set_key(rt, me, rt->atom[A_length], mk_num(0), 1)); return UNDEF; } JV v = get_elem(rt, me, mk_num(len - 1)); CHECK(v); if (CLS(o) != O_ARRAY) { JV k = to_key(rt, mk_num(len - 1)); if (delete_key(rt, o, k) < 0) return EXC; } CHECK(set_key(rt, me, rt->atom[A_length], mk_num(len - 1), 1)); return v; }
/* moves for real arrays; anything else goes through a dense copy */
static JV splice(RT *rt, JObj *o, u32 at, u32 del, int n, JV *add, JObj **removed)
{
    if (o->h.b & (OF_FROZEN | OF_NOEXT)) return TYPE_ERR("The array is frozen");
    JObj *r = new_array(rt, (int)(del < 1000000 ? del : 0));
    for (u32 i = 0; i < del; i++) CHECK(arr_push(rt, r, at + i < o->acap ? o->arr[at + i] : EMPTY));
    u32 len = o->alen, nl = len - del + (u32)n;
    if (len > (1u << 26) || nl > (1u << 26)) return RANGE_ERR("The array is too long");
    if (nl) { JV keep = nl > len ? UNDEF : EMPTY; (void)keep; if (nl > o->acap || len > o->acap) { u32 want = nl > len ? nl : len; JV last = want <= len && want - 1 < o->acap ? o->arr[want - 1] : EMPTY; u32 al = o->alen; CHECK(set_idx(rt, o, want - 1, last)); o->alen = al; } }
    if (o->arr && len > at + del) memmove(o->arr + at + n, o->arr + at + del, (size_t)(len - at - del) * sizeof(JV));
    for (int i = 0; i < n; i++) o->arr[at + (u32)i] = add[i];
    for (u32 i = nl; i < len && i < o->acap; i++) o->arr[i] = EMPTY;
    o->alen = nl;
    if (removed) *removed = r;
    return UNDEF;
}
static JV generic_arr(RT *rt, JObj *o, double len, JObj **a) { if (CLS(o) == O_ARRAY) { *a = o; return UNDEF; } if (len > 1000000) return RANGE_ERR("The array is too long"); *a = new_array(rt, (int)len); for (u32 i = 0; i < (u32)len; i++) { JV v; int h = elem(rt, o, i, &v); if (h < 0) return EXC; arr_push(rt, *a, h ? v : EMPTY); } return UNDEF; }
static JV write_back(RT *rt, JObj *o, double len, JObj *a) { if (a == o) return UNDEF; for (u32 i = 0; i < a->alen; i++) { if (a->arr[i] == EMPTY) { if (delete_key(rt, o, idx_key(rt, i)) < 0) return EXC; } else CHECK(set_elem(rt, mk_obj(o), mk_num(i), a->arr[i], 1)); } for (u32 i = a->alen; i < (u32)len; i++) if (delete_key(rt, o, idx_key(rt, i)) < 0) return EXC; return set_key(rt, mk_obj(o), rt->atom[A_length], mk_num(a->alen), 1); }
F(arr_splice)                                                /* 0 splice, 1 shift, 2 unshift, 3 toSpliced */
{
    UNUSED;
    THISARR;
    JObj *a, *r = NULL;
    if (magic == 3) { JV x[1] = { me }; JV c = arr_from(rt, UNDEF, 1, x, 0); CHECK(c); a = OBJ(c); } else CHECK(generic_arr(rt, o, len, &a));
    u32 at = 0, del = 0;
    int n = 0;
    if (magic == 1) { if (!a->alen) { return UNDEF; } del = 1; }
    else if (magic == 2) n = argc;
    else { if (argc) { INT_(s, argv[0]); at = rel(s, a->alen); } if (argc == 1) del = a->alen - at; else if (argc > 1) { INT_(d, argv[1]); del = d < 0 ? 0 : d > a->alen - at ? a->alen - at : (u32)d; n = argc - 2; } }
    CHECK(splice(rt, a, at, del, n, magic == 2 ? argv : argv + 2, &r));
    if (magic == 3) return mk_obj(a);
    CHECK(write_back(rt, o, len, a));
    if (magic == 1) return r->arr[0] == EMPTY ? UNDEF : r->arr[0];
    return magic == 2 ? mk_num(a->alen) : mk_obj(r);
}
F(arr_slice)
{
    UNUSED;
    THISARR;
    INT_(s, ARG(0));
    double e = len;
    if (!is_undef(ARG(1))) { INT_(q, argv[1]); e = q; }
    double a = s < 0 ? fmax(0, len + s) : fmin(s, len), z = e < 0 ? fmax(0, len + e) : fmin(e, len);
    if (z - a > (1 << 26)) return RANGE_ERR("The array is too long");
    JObj *r = new_array(rt, z > a ? (int)(z - a) : 0);
    for (double i = a; i < z; i++) { JV v; int h = elem(rt, o, (u32)i, &v); if (h < 0) return EXC; arr_push(rt, r, h ? v : EMPTY); if (!h && tick(rt)) return EXC; }
    return mk_obj(r);
}
F(arr_concat)
{
    UNUSED;
    JObj *r = new_array(rt, 0);
    OBJARG(me, self);
    for (int i = -1; i < argc; i++) {
        JV v = i < 0 ? mk_obj(me) : argv[i];
        int sp = is_cls(v, O_ARRAY);
        if (is_obj(v)) { JV q = get_key(rt, v, rt->sym[Y_isConcat]); CHECK(q); if (!is_undef(q) && !is_obj(q)) sp = to_bool(rt, q); }
        if (!sp) { CHECK(arr_push(rt, r, v)); continue; }
        int ok;
        double n = len_of(rt, OBJ(v), &ok);
        if (!ok) return EXC;
        for (double k = 0; k < n; k++) { JV e; int h = elem(rt, OBJ(v), (u32)k, &e); if (h < 0) return EXC; CHECK(arr_push(rt, r, h ? e : EMPTY)); }
    }
    return mk_obj(r);
}
static JV join(RT *rt, JObj *o, double len, JStr *sep)
{
    if (rt->cbdepth > 200) return rt->atom[A_empty];
    u16 *b = NULL;
    u32 n = 0, cap = 0;
    rt->cbdepth++;
    for (double i = 0; i < len; i++) {
        JV v; int h = elem(rt, o, (u32)i, &v);
        if (h > 0 && !is_nullish(v)) { if (is_obj(v) && OBJ(v) == o) v = rt->atom[A_empty]; v = to_str(rt, v); } else if (h >= 0) v = rt->atom[A_empty];
        if (h < 0 || is_exc(v) || tick(rt)) { rt->cbdepth--; wf(rt->m, b); return EXC; }
        JStr *s = flat(rt, STR(v));
        u32 add = s->len + (i > 0 ? sep->len : 0);
        if (n + add > (1u << 26)) { rt->cbdepth--; wf(rt->m, b); return RANGE_ERR("Invalid string length"); }
        if (n + add > cap) { cap = (n + add) * 2 + 32; b = wr(rt->m, b, (size_t)cap * 2); }
        if (i > 0) { memcpy(b + n, sep->s, (size_t)sep->len * 2); n += sep->len; }
        memcpy(b + n, s->s, (size_t)s->len * 2); n += s->len;
    }
    rt->cbdepth--;
    JV r = str_u16(rt, b, (int)n);
    wf(rt->m, b);
    return r;
}
F(arr_join) { UNUSED; THISARR; SARG(sep, magic || is_undef(ARG(0)) ? rt->small[','] : argv[0]); return join(rt, o, len, sep); }
F(arr_reverse) { UNUSED; THISARR; JObj *a; if (magic) { JV c = arr_from(rt, UNDEF, 1, &me, 0); CHECK(c); a = OBJ(c); } else CHECK(generic_arr(rt, o, len, &a)); if (a->h.b & OF_FROZEN) return TYPE_ERR("The array is frozen"); if (a->alen > a->acap) return magic ? mk_obj(a) : me; for (u32 i = 0, k = a->alen; i + 1 < k; i++) { k--; JV t = a->arr[i]; a->arr[i] = a->arr[k]; a->arr[k] = t; } if (magic) return mk_obj(a); CHECK(write_back(rt, o, len, a)); return me; }
F(arr_indexof)                                               /* 0 indexOf, 1 lastIndexOf, 2 includes */
{
    UNUSED;
    THISARR;
    double i = magic == 1 ? len - 1 : 0;
    if (argc > 1) { INT_(s, argv[1]); i = magic == 1 ? (s < 0 ? len + s : fmin(s, len - 1)) : (s < 0 ? fmax(0, len + s) : s); }
    for (; magic == 1 ? i >= 0 : i < len; i += magic == 1 ? -1 : 1) {
        JV v; int h = elem(rt, o, (u32)i, &v);
        if (h < 0 || tick(rt)) return EXC;
        if (!h) { if (magic != 2) continue; v = UNDEF; }
        if (magic == 2 ? same_value0(rt, v, ARG(0)) : strict_eq(rt, v, ARG(0))) return magic == 2 ? JTRUE : mk_num(i);
    }
    return magic == 2 ? JFALSE : mk_num(-1);
}
/* results of map, filter, slice and concat have the class of their array (its constructor does not run) */
static JObj *like(RT *rt, JObj *r, JV self) { if (is_cls(self, O_ARRAY) && OBJ(self)->proto) r->proto = OBJ(self)->proto; (void)rt; return r; }
F(arr_each)                                                  /* 0 forEach, 1 map, 2 filter, 3 some, 4 every, 5 find, 6 findIndex, 7 findLast, 8 findLastIndex */
{
    UNUSED;
    THISARR;
    JV f = ARG(0), t = ARG(1);
    NEED_FN(f);
    JObj *r = magic == 1 || magic == 2 ? like(rt, new_array(rt, 0), self) : NULL;
    if (magic == 1) { if (len > (1 << 26)) return RANGE_ERR("The array is too long"); r->alen = (u32)len; }
    int back = magic >= 7;
    for (double k = 0; k < len; k++) {
        double i = back ? len - 1 - k : k;
        JV v; int h = elem(rt, o, (u32)i, &v);
        if (h < 0 || tick(rt)) return EXC;
        if (!h) { if (magic < 5) continue; v = UNDEF; }
        JV a[3] = { v, mk_num(i), me }, q = js_call(rt, f, t, 3, a);
        CHECK(q);
        switch (magic) {
        case 1: CHECK(set_idx(rt, r, (u32)i, q)); break;
        case 2: if (to_bool(rt, q)) CHECK(arr_push(rt, r, v)); break;
        case 3: if (to_bool(rt, q)) return JTRUE; break;
        case 4: if (!to_bool(rt, q)) return JFALSE; break;
        case 5: case 7: if (to_bool(rt, q)) return v; break;
        case 6: case 8: if (to_bool(rt, q)) return mk_num(i); break;
        }
    }
    return magic == 1 || magic == 2 ? mk_obj(r) : magic == 3 ? JFALSE : magic == 4 ? JTRUE : magic == 6 || magic == 8 ? mk_num(-1) : UNDEF;
}
F(arr_reduce)
{
    UNUSED;
    THISARR;
    JV f = ARG(0), acc = ARG(1);
    NEED_FN(f);
    int have = argc > 1;
    for (double k = 0; k < len; k++) {
        double i = magic ? len - 1 - k : k;
        JV v; int h = elem(rt, o, (u32)i, &v);
        if (h < 0 || tick(rt)) return EXC;
        if (!h) continue;
        if (!have) { acc = v; have = 1; continue; }
        JV a[4] = { acc, v, mk_num(i), me };
        acc = js_call(rt, f, UNDEF, 4, a);
        CHECK(acc);
    }
    if (!have) return TYPE_ERR("Reduce of empty array with no initial value");
    return acc;
}
typedef struct { JV v; JStr *s; } SK;
static int sort_cmp(RT *rt, JV f, SK *a, SK *b, int *bad)
{
    if (is_undef(a->v) || is_undef(b->v)) return is_undef(a->v) - is_undef(b->v);
    if (is_undef(f)) return str_cmp(rt, a->s, b->s);
    JV x[2] = { a->v, b->v }, r = js_call(rt, f, UNDEF, 2, x);
    int ok = 1;
    double d = is_exc(r) ? 0 : to_num(rt, r, &ok);
    if (is_exc(r) || !ok) { *bad = 1; return 0; }
    return d < 0 ? -1 : d > 0;
}
static JV sort(RT *rt, JObj *a, JV f)                        /* merge sort: stable; the elements stay visible to the collector in a second array */
{
    u32 n = 0, len = a->alen;
    if (len > a->acap) len = a->acap;
    JObj *keep = new_array(rt, 0), *strs = new_array(rt, 0);
    for (u32 i = 0; i < len; i++) if (a->arr[i] != EMPTY) { CHECK(arr_push(rt, keep, a->arr[i])); n++; }
    if (n < 2) { if (n) { a->arr[0] = keep->arr[0]; for (u32 i = 1; i < len; i++) a->arr[i] = EMPTY; } return UNDEF; }
    SK *x = wan(rt->m, n, 2 * sizeof(SK)), *y = x + n;
    for (u32 i = 0; i < n; i++) {
        x[i].v = keep->arr[i];
        if (is_undef(f) && !is_undef(x[i].v)) { JV s = to_str(rt, x[i].v); if (is_exc(s)) { wf(rt->m, x); return EXC; } x[i].s = flat(rt, STR(s)); arr_push(rt, strs, s); }
    }
    int bad = 0;
    for (u32 w = 1; w < n && !bad; w *= 2) {
        for (u32 l = 0; l < n && !bad; l += 2 * w) {
            u32 m = l + w < n ? l + w : n, h = l + 2 * w < n ? l + 2 * w : n, i = l, j = m, k = l;
            while (i < m && j < h && !bad) { if (tick(rt)) bad = 1; else y[k++] = sort_cmp(rt, f, &x[i], &x[j], &bad) <= 0 ? x[i++] : x[j++]; }
            while (i < m) y[k++] = x[i++];
            while (j < h) y[k++] = x[j++];
        }
        SK *t = x; x = y; y = t;
    }
    if (!bad) { if (a->acap < n || a->alen < n) { for (u32 i = 0; i < n; i++) set_idx(rt, a, i, x[i].v); } else { for (u32 i = 0; i < n; i++) a->arr[i] = x[i].v; for (u32 i = n; i < a->alen && i < a->acap; i++) a->arr[i] = EMPTY; } }
    wf(rt->m, x < y ? x : y);
    KEEP(keep); KEEP(strs);
    return bad ? EXC : UNDEF;
}
F(arr_sort) { UNUSED; THISARR; JV f = ARG(0); JObj *a; if (!is_undef(f)) NEED_FN(f); if (magic) { JV c = arr_from(rt, UNDEF, 1, &me, 0); CHECK(c); a = OBJ(c); } else CHECK(generic_arr(rt, o, len, &a)); if (a->h.b & OF_FROZEN) return TYPE_ERR("The array is frozen"); CHECK(sort(rt, a, f)); if (magic) return mk_obj(a); CHECK(write_back(rt, o, len, a)); return me; }
static JV flatten(RT *rt, JObj *to, JObj *o, double depth, JV f, JV t)
{
    int ok;
    double len = len_of(rt, o, &ok);
    if (!ok) return EXC;
    if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
    for (double i = 0; i < len; i++) {
        JV v; int h = elem(rt, o, (u32)i, &v);
        if (h < 0 || tick(rt)) return EXC;
        if (!h) continue;
        if (!is_undef(f)) { JV a[3] = { v, mk_num(i), mk_obj(o) }; v = js_call(rt, f, t, 3, a); CHECK(v); }
        if (depth >= 1 && is_cls(v, O_ARRAY)) CHECK(flatten(rt, to, OBJ(v), depth - 1, UNDEF, UNDEF)); else CHECK(arr_push(rt, to, v));
    }
    return UNDEF;
}
F(arr_flat) { UNUSED; OBJARG(o, self); JObj *r = new_array(rt, 0); if (magic) { NEED_FN(ARG(0)); CHECK(flatten(rt, r, o, 1, argv[0], ARG(1))); return mk_obj(r); } double d = 1; if (!is_undef(ARG(0))) { INT_(q, argv[0]); d = q; } CHECK(flatten(rt, r, o, d, UNDEF, UNDEF)); return mk_obj(r); }
F(arr_fill) { UNUSED; THISARR; INT_(s, ARG(1)); double e = len; if (!is_undef(ARG(2))) { INT_(q, argv[2]); e = q; } double a = s < 0 ? fmax(0, len + s) : fmin(s, len), z = e < 0 ? fmax(0, len + e) : fmin(e, len); if (z > (1 << 26)) return RANGE_ERR("The array is too long"); for (; a < z; a++) { if (CLS(o) == O_ARRAY && (u32)a >= o->acap && z - a > 1) { u32 l = o->alen; CHECK(set_idx(rt, o, (u32)z - 1, UNDEF)); if (l > o->alen) o->alen = l; } CHECK(set_elem(rt, me, mk_num(a), ARG(0), 1)); if (tick(rt)) return EXC; } return me; }
F(arr_at) { UNUSED; THISARR; INT_(i, ARG(0)); if (i < 0) i += len; return i < 0 || i >= len ? UNDEF : get_elem(rt, me, mk_num(i)); }
F(arr_with) { UNUSED; THISARR; INT_(i, ARG(0)); if (i < 0) i += len; if (i < 0 || i >= len) return RANGE_ERR("Invalid index"); JV c = arr_from(rt, UNDEF, 1, &me, 0); CHECK(c); CHECK(set_idx(rt, OBJ(c), (u32)i, ARG(1))); return c; }
F(arr_copywithin) { UNUSED; THISARR; INT_(t, ARG(0)); INT_(s, ARG(1)); double e = len; if (!is_undef(ARG(2))) { INT_(q, argv[2]); e = q; } JObj *a; CHECK(generic_arr(rt, o, len, &a)); u32 n = a->alen, to = rel(t, n), fr = rel(s, n), en = rel(e, n); JObj *c = new_array(rt, 0); for (u32 i = fr; i < en; i++) CHECK(arr_push(rt, c, get_idx(rt, mk_obj(a), i))); for (u32 i = 0; i < c->alen && to + i < n; i++) CHECK(set_idx(rt, a, to + i, c->arr[i])); CHECK(write_back(rt, o, len, a)); return me; }
F(arr_iter) { UNUSED; OBJARG(o, self); JObj *it = new_obj(rt, O_ITER, rt->proto[PR_ARRITER]); it->v = mk_obj(o); it->h.x = (u32)magic; it->alen = 0; return mk_obj(it); }      /* 0 values, 1 keys, 2 entries; the place is in u */
F(arriter_next)
{
    UNUSED;
    if (!is_cls(self, O_ITER)) return TYPE_ERR("Not an array iterator");
    JObj *it = OBJ(self);
    if (is_undef(it->v)) return iter_result(rt, UNDEF, 1);
    JObj *o = OBJ(it->v);
    int ok = 1;
    double len = CLS(o) == O_TYPED ? typed_len(o) : len_of(rt, o, &ok);
    if (!ok) return EXC;
    size_t i = (size_t)(uintptr_t)it->u;
    if (it->h.x == 3) {                                      /* a string: by code points */
        JStr *s = flat(rt, STR(o->v));
        if (i >= s->len) { it->v = UNDEF; return iter_result(rt, UNDEF, 1); }
        int m = s->s[i] >= 0xD800 && s->s[i] < 0xDC00 && i + 1 < s->len && s->s[i + 1] >= 0xDC00 && s->s[i + 1] < 0xE000 ? 2 : 1;
        it->u = (void *)(uintptr_t)(i + (size_t)m);
        return iter_result(rt, str_u16(rt, s->s + i, m), 0);
    }
    if (i >= len) { it->v = UNDEF; return iter_result(rt, UNDEF, 1); }
    it->u = (void *)(uintptr_t)(i + 1);
    if (it->h.x == 1) return iter_result(rt, mk_num((double)i), 0);
    JV v = get_idx(rt, it->v, (u32)i);
    CHECK(v);
    if (it->h.x == 2) { JObj *e = new_array(rt, 2); arr_push(rt, e, mk_num((double)i)); arr_push(rt, e, v); v = mk_obj(e); }
    return iter_result(rt, v, 0);
}
F(ret_self) { UNUSED; return self; }

/* ==== String ========================================================================================= */
static JV this_str(RT *rt, JV self) { if (is_str(self)) return self; if (is_nullish(self)) return TYPE_ERR("String method called on null or undefined"); if (is_cls(self, O_STRING)) return OBJ(self)->v; return to_str(rt, self); }
#define THISSTR JStr *s; { JV t_ = this_str(rt, self); CHECK(t_); s = flat(rt, STR(t_)); }
F(str_ctor) { UNUSED; JV nt = rt->newt, v = argc ? (is_sym(argv[0]) && !is_obj(nt) ? str_cat(rt, str_c(rt, "Symbol("), str_cat(rt, ((JSym *)PTR(argv[0]))->desc ? mk_str(((JSym *)PTR(argv[0]))->desc) : rt->atom[A_empty], rt->small[')'])) : to_str(rt, argv[0])) : rt->atom[A_empty]; CHECK(v); if (!is_obj(nt)) return v; JObj *o = new_obj(rt, O_STRING, proto_for(rt, nt, PR_STRING)); o->v = v; return mk_obj(o); }
F(str_tostring) { UNUSED; if (is_str(self)) return self; if (is_cls(self, O_STRING)) return OBJ(self)->v; return TYPE_ERR("Not a string"); }
F(str_fromcode) { UNUSED; u16 *b = wan(rt->m, (size_t)argc * 2 + 1, 2); int n = 0; for (int i = 0; i < argc; i++) { int ok; double d = to_num(rt, argv[i], &ok); if (!ok) { wf(rt->m, b); return EXC; } if (magic) { if (d < 0 || d > 0x10FFFF || d != (int)d) { wf(rt->m, b); return RANGE_ERR("Invalid code point"); } u32 c = (u32)d; if (c >= 0x10000) { c -= 0x10000; b[n++] = (u16)(0xD800 + (c >> 10)); b[n++] = (u16)(0xDC00 + (c & 1023)); } else b[n++] = (u16)c; } else b[n++] = (u16)to_i32(d); } JV r = str_u16(rt, b, n); wf(rt->m, b); return r; }
F(str_raw_) { UNUSED; JV r = is_obj(ARG(0)) ? get_c(rt, argv[0], "raw") : UNDEF; CHECK(r); OBJARG(o, r); int ok; double n = len_of(rt, o, &ok); if (!ok) return EXC; JV out = rt->atom[A_empty]; for (u32 i = 0; i < (u32)n && i < 100000; i++) { JV p = to_str(rt, get_idx(rt, r, i)); CHECK(p); out = str_cat(rt, out, p); CHECK(out); if (i + 1 < (u32)n && (int)i + 1 < argc) { p = to_str(rt, argv[i + 1]); CHECK(p); out = str_cat(rt, out, p); CHECK(out); } } return out; }
F(str_charat) { UNUSED; THISSTR; INT_(i, ARG(0)); if (magic == 3 && i < 0) i += s->len; if (i < 0 || i >= s->len) return magic == 0 ? rt->atom[A_empty] : magic == 1 ? mk_num(NAN) : UNDEF; u32 k = (u32)i; if (magic == 1) return mk_num(s->s[k]); if (magic == 2) { u32 c = s->s[k]; if (c >= 0xD800 && c < 0xDC00 && k + 1 < s->len && s->s[k + 1] >= 0xDC00 && s->s[k + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (s->s[k + 1] - 0xDC00u); return mk_num(c); } return str_u16(rt, s->s + k, 1); }
static int find16(const u16 *s, int n, const u16 *w, int m, int at) { if (m == 0) return at <= n ? at : n; for (int i = at; i + m <= n; i++) if (s[i] == w[0] && !memcmp(s + i, w, (size_t)m * 2)) return i; return -1; }
F(str_indexof)                                               /* 0 indexOf, 1 lastIndexOf, 2 includes, 3 startsWith, 4 endsWith */
{
    UNUSED;
    THISSTR;
    if (magic >= 2 && is_cls(ARG(0), O_REGEX)) return TYPE_ERR("The argument must not be a regular expression");
    SARG(w, ARG(0));
    int n = (int)s->len, m = (int)w->len, at = magic == 1 || magic == 4 ? n : 0;
    if (argc > 1 && !is_undef(argv[1])) { DBL(d, argv[1]); if (d == d) at = d < 0 ? 0 : d > n ? n : (int)d; }
    if (magic == 3) return mk_bool(at + m <= n && !memcmp(s->s + at, w->s, (size_t)m * 2));
    if (magic == 4) return mk_bool(at - m >= 0 && !memcmp(s->s + at - m, w->s, (size_t)m * 2));
    if (magic == 1) { for (int i = imin(at, n - m); i >= 0; i--) if (!memcmp(s->s + i, w->s, (size_t)m * 2)) return mk_num(i); return mk_num(-1); }
    int r = find16(s->s, n, w->s, m, at);
    return magic == 2 ? mk_bool(r >= 0) : mk_num(r);
}
F(str_slice)                                                 /* 0 slice, 1 substring, 2 substr */
{
    UNUSED;
    THISSTR;
    double n = s->len, e = n;
    INT_(a, ARG(0));
    if (!is_undef(ARG(1))) { INT_(q, argv[1]); e = q; }
    if (magic == 0) { a = a < 0 ? fmax(0, n + a) : fmin(a, n); e = e < 0 ? fmax(0, n + e) : fmin(e, n); }
    else if (magic == 1) { a = fmin(fmax(a, 0), n); e = fmin(fmax(e, 0), n); if (a > e) { double t = a; a = e; e = t; } }
    else { a = a < 0 ? fmax(0, n + a) : fmin(a, n); e = is_undef(ARG(1)) ? n : fmin(a + fmax(e, 0), n); }
    return e > a ? (a == 0 && e == n ? mk_str(s) : str_u16(rt, s->s + (u32)a, (int)(e - a))) : rt->atom[A_empty];
}
static u32 up(u32 c) { if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c; if ((c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F)) return c - 32; if (c >= 0x450 && c <= 0x45F) return c - 80; if (((c >= 0x100 && c < 0x130) || (c >= 0x132 && c < 0x138) || (c >= 0x14A && c < 0x178)) && c & 1) return c - 1; if (((c >= 0x139 && c < 0x149) || (c >= 0x179 && c < 0x17F)) && !(c & 1)) return c - 1; if (c == 0x3C2) return 0x3A3; if (c == 0xFF) return 0x178; return c; }
static u32 low(u32 c) { if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c; if ((c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F)) return c + 32; if (c >= 0x400 && c <= 0x40F) return c + 80; if (((c >= 0x100 && c < 0x130) || (c >= 0x132 && c < 0x138) || (c >= 0x14A && c < 0x178)) && !(c & 1)) return c + 1; if (((c >= 0x139 && c < 0x149) || (c >= 0x179 && c < 0x17F)) && c & 1) return c + 1; if (c == 0x178) return 0xFF; return c; }
F(str_case) { UNUSED; THISSTR; int ss = 0; if (magic) for (u32 i = 0; i < s->len; i++) ss += s->s[i] == 0xDF; u16 *b = wa(rt->m, ((size_t)s->len + (size_t)ss + 1) * 2); int n = 0; for (u32 i = 0; i < s->len; i++) { if (magic && s->s[i] == 0xDF) { b[n++] = 'S'; b[n++] = 'S'; } else b[n++] = (u16)(magic ? up(s->s[i]) : low(s->s[i])); } JV r = str_u16(rt, b, n); wf(rt->m, b); return r; }
static int sp16(int c) { return c == ' ' || (c >= 9 && c <= 13) || c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000; }
F(str_trim) { UNUSED; THISSTR; u32 a = 0, z = s->len; if (magic != 2) while (a < z && sp16(s->s[a])) a++; if (magic != 1) while (z > a && sp16(s->s[z - 1])) z--; return a == 0 && z == s->len ? mk_str(s) : str_u16(rt, s->s + a, (int)(z - a)); }
F(str_pad) { UNUSED; THISSTR; INT_(n, ARG(0)); SARG(f, is_undef(ARG(1)) ? rt->small[' '] : argv[1]); if (n <= s->len || !f->len) return mk_str(s); if (n > (1 << 26)) return RANGE_ERR("Invalid string length"); u32 add = (u32)n - s->len; u16 *b = wa(rt->m, (size_t)n * 2 + 2); u32 k = 0; if (magic) { memcpy(b, s->s, (size_t)s->len * 2); k = s->len; } for (u32 i = 0; i < add; i++) b[k++] = f->s[i % f->len]; if (!magic) memcpy(b + k, s->s, (size_t)s->len * 2); JV r = str_u16(rt, b, (int)n); wf(rt->m, b); return r; }
F(str_repeat) { UNUSED; THISSTR; INT_(n, ARG(0)); if (n < 0 || isinf(n)) return RANGE_ERR("Invalid count value"); if (!s->len || !n) return rt->atom[A_empty]; if (n * s->len > (1 << 26)) return RANGE_ERR("Invalid string length"); u32 t = (u32)n * s->len; u16 *b = wa(rt->m, (size_t)t * 2); for (u32 i = 0; i < t; i++) b[i] = s->s[i % s->len]; JV r = str_u16(rt, b, (int)t); wf(rt->m, b); return r; }
F(str_concat) { UNUSED; JV r = this_str(rt, self); CHECK(r); for (int i = 0; i < argc; i++) { JV v = to_str(rt, argv[i]); CHECK(v); r = str_cat(rt, r, v); CHECK(r); } return r; }
F(str_locale) { UNUSED; THISSTR; SARG(b, ARG(0)); u32 n = s->len < b->len ? s->len : b->len; for (int pass = 0; pass < 2; pass++) { for (u32 i = 0; i < n; i++) { u32 x = s->s[i], y = b->s[i]; if (!pass) { x = low(x); y = low(y); int lx = sp16((int)x) ? 0 : x < '0' || (x > '9' && x < 'a') ? 1 : 2, ly = sp16((int)y) ? 0 : y < '0' || (y > '9' && y < 'a') ? 1 : 2; if (lx != ly) return mk_num(lx < ly ? -1 : 1); } else if (x != y) return mk_num(x > y ? -1 : 1); if (x != y) return mk_num(x < y ? -1 : 1); } if (s->len != b->len) return mk_num(s->len < b->len ? -1 : 1); } return mk_num(0); }
F(str_normalize) { UNUSED; return this_str(rt, self); }      /* (no composition here) */
F(str_iter) { UNUSED; JV v = this_str(rt, self); CHECK(v); JObj *it = new_obj(rt, O_ITER, rt->proto[PR_ARRITER]), *o = new_obj(rt, O_STRING, rt->proto[PR_STRING]); o->v = v; it->v = mk_obj(o); it->h.x = 3; return mk_obj(it); }
F(str_html) { UNUSED; return this_str(rt, self); }

/* ---- regular expressions ---- */
JV regex_new(RT *rt, JStr *src, JStr *flags)
{
    char fl[16];
    int n = 0;
    const char *er;
    src = flat(rt, src); flags = flat(rt, flags);
    for (u32 i = 0; i < flags->len && n < 15; i++) fl[n++] = flags->s[i] < 128 ? (char)flags->s[i] : '?';
    fl[n] = 0;
    Regex *re = re_compile(rt, src->s, (int)src->len, fl, &er);
    if (!re) return throw_err(rt, PR_SYNTAXERROR, "Invalid regular expression: %s", er);
    JObj *o = new_obj(rt, O_REGEX, rt->proto[PR_REGEX]);
    o->u = re; o->v = mk_str(src); o->u2 = flags;            /* (u2 is marked in lib_mark) */
    def(rt, o, "lastIndex", mk_num(0), PF_W);
    return mk_obj(o);
}
F(re_ctor)
{
    UNUSED;
    JV p = ARG(0), f = ARG(1);
    JV nt = rt->newt;
    if (is_cls(p, O_REGEX)) { if (is_undef(f)) f = mk_str((JStr *)OBJ(p)->u2); p = OBJ(p)->v; }
    p = is_undef(p) ? str_c(rt, "(?:)") : to_str(rt, p); CHECK(p);
    if (!STR(p)->len) p = str_c(rt, "(?:)");
    f = is_undef(f) ? rt->atom[A_empty] : to_str(rt, f); CHECK(f);
    JV r = regex_new(rt, STR(p), STR(f));
    if (!is_exc(r) && is_obj(nt)) OBJ(r)->proto = proto_for(rt, nt, PR_REGEX);
    return r;
}
static JV last_index(RT *rt, JObj *o, double *d) { JV v = get_from(rt, o, rt->atom[A_lastIndex], mk_obj(o)); CHECK(v); int ok; *d = to_int(rt, v, &ok); return ok ? UNDEF : EXC; }
static JV match_array(RT *rt, Regex *re, JStr *s, int *cap)
{
    JObj *a = new_array(rt, re_ncap(re)), *g = NULL;
    for (int i = 0; i < re_ncap(re); i++) {
        JV v = cap[2 * i] < 0 || cap[2 * i + 1] < 0 ? UNDEF : str_u16(rt, s->s + cap[2 * i], cap[2 * i + 1] - cap[2 * i]);
        arr_push(rt, a, v);
        const char *n = re_group_name(re, i);
        if (n) { if (!g) g = new_obj(rt, O_OBJECT, NULL); def(rt, g, n, v, PF_ALL); }
    }
    def(rt, a, "index", mk_num(cap[0]), PF_ALL); def(rt, a, "input", mk_str(s), PF_ALL); def(rt, a, "groups", g ? mk_obj(g) : UNDEF, PF_ALL);
    return mk_obj(a);
}
/* runs the expression at its lastIndex (g, y) or at 0; 1 found, 0 not, -1 exception */
static int re_step(RT *rt, JObj *o, JStr *s, int *cap)
{
    Regex *re = o->u;
    double at = 0;
    int st = re_flag(re, 'g') || re_flag(re, 'y');
    if (st && is_exc(last_index(rt, o, &at))) return -1;
    if (at < 0 || at > s->len) { set_key(rt, mk_obj(o), rt->atom[A_lastIndex], mk_num(0), 0); return 0; }
    int r = re_exec(rt, re, s->s, (int)s->len, (int)at, cap);
    if (st && r >= 0) set_key(rt, mk_obj(o), rt->atom[A_lastIndex], mk_num(r ? cap[1] : 0), 0);
    return r;
}
#define THISRE if (!is_cls(self, O_REGEX)) return TYPE_ERR("Not a regular expression"); JObj *o = OBJ(self); Regex *re = o->u
#define CAPS(re) int *cap = wan(rt->m, (size_t)re_ncap(re) * 2, sizeof(int))
F(re_exec_) { UNUSED; THISRE; SARG(s, ARG(0)); CAPS(re); int r = re_step(rt, o, s, cap); JV v = r < 0 ? EXC : magic ? mk_bool(r) : r ? match_array(rt, re, s, cap) : JNULL; wf(rt->m, cap); return v; }
F(re_tostring) { UNUSED; if (!is_cls(self, O_REGEX)) return str_c(rt, "/(?:)/"); JV r = str_cat(rt, rt->small['/'], OBJ(self)->v); CHECK(r); r = str_cat(rt, r, rt->small['/']); CHECK(r); return str_cat(rt, r, mk_str((JStr *)OBJ(self)->u2)); }
F(re_get) { UNUSED; if (!is_cls(self, O_REGEX)) return UNDEF; if (magic == 0) return OBJ(self)->v; if (magic == 1) return mk_str((JStr *)OBJ(self)->u2); return mk_bool(re_flag(OBJ(self)->u, magic)); }
static JV as_regex(RT *rt, JV v, const char *fl) { if (is_cls(v, O_REGEX)) return v; if (is_undef(v)) v = str_c(rt, "(?:)"); v = to_str(rt, v); CHECK(v); return regex_new(rt, STR(v), STR(str_c(rt, fl))); }
F(str_match)                                                 /* 0 match, 1 matchAll, 2 search */
{
    UNUSED;
    THISSTR;
    JV rv = as_regex(rt, ARG(0), magic == 1 ? "g" : "");
    CHECK(rv);
    JObj *o = OBJ(rv);
    Regex *re = o->u;
    CAPS(re);
    JV out = JNULL;
    if (magic == 2) { int r = re_exec(rt, re, s->s, (int)s->len, 0, cap); out = r < 0 ? EXC : mk_num(r ? cap[0] : -1); }
    else if (!re_flag(re, 'g')) { if (magic == 1) out = TYPE_ERR("matchAll needs a regular expression with the g flag"); else { int r = re_step(rt, o, s, cap); out = r < 0 ? EXC : r ? match_array(rt, re, s, cap) : JNULL; } }
    else {
        JObj *a = new_array(rt, 0);
        int at = 0, r;
        while (at <= (int)s->len && (r = re_exec(rt, re, s->s, (int)s->len, at, cap)) != 0) {
            if (r < 0 || is_exc(arr_push(rt, a, magic ? match_array(rt, re, s, cap) : str_u16(rt, s->s + cap[0], cap[1] - cap[0])))) { wf(rt->m, cap); return EXC; }
            at = cap[1] > cap[0] ? cap[1] : cap[1] + 1;
        }
        if (!magic) set_key(rt, rv, rt->atom[A_lastIndex], mk_num(0), 0);
        out = magic ? arr_iter(rt, mk_obj(a), 0, NULL, 0) : a->alen ? mk_obj(a) : JNULL;
    }
    wf(rt->m, cap);
    return out;
}
typedef struct { u16 *p; u32 n, cap; RT *rt; } B16;
static int b16(B16 *b, const u16 *s, u32 n) { if (b->n + n > (1u << 27)) { throw_err(b->rt, PR_RANGEERROR, "Invalid string length"); return 0; } if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 32; b->p = wr(b->rt->m, b->p, (size_t)b->cap * 2); } if (n) memcpy(b->p + b->n, s, (size_t)n * 2); b->n += n; return 1; }
/* one replacement: $1 $& $` $' $<name>, or what the function returns */
static int put_repl(RT *rt, B16 *b, JStr *s, int *cap, int nc, Regex *re, JV with)
{
    if (is_callable(with)) {
        JObj *a = new_array(rt, nc + 3), *g = NULL;
        for (int i = 0; i < nc; i++) { JV v = cap[2 * i] < 0 || cap[2 * i + 1] < 0 ? UNDEF : str_u16(rt, s->s + cap[2 * i], cap[2 * i + 1] - cap[2 * i]); arr_push(rt, a, v); const char *n = re ? re_group_name(re, i) : NULL; if (n) { if (!g) g = new_obj(rt, O_OBJECT, NULL); def(rt, g, n, v, PF_ALL); } }
        arr_push(rt, a, mk_num(cap[0])); arr_push(rt, a, mk_str(s));
        if (g) arr_push(rt, a, mk_obj(g));
        JV r = js_call(rt, with, UNDEF, (int)a->alen, a->arr);
        KEEP(a);
        if (is_exc(r) || is_exc(r = to_str(rt, r))) return 0;
        JStr *q = flat(rt, STR(r));
        return b16(b, q->s, q->len);
    }
    JStr *w = STR(with);
    for (u32 i = 0; i < w->len; i++) {
        int c = w->s[i], d = i + 1 < w->len ? w->s[i + 1] : 0;
        if (c != '$' || !d) { if (!b16(b, w->s + i, 1)) return 0; continue; }
        if (d == '$') { i++; if (!b16(b, w->s + i, 1)) return 0; }
        else if (d == '&') { i++; if (!b16(b, s->s + cap[0], (u32)(cap[1] - cap[0]))) return 0; }
        else if (d == '`') { i++; if (!b16(b, s->s, (u32)cap[0])) return 0; }
        else if (d == '\'') { i++; if (!b16(b, s->s + cap[1], s->len - (u32)cap[1])) return 0; }
        else if (d >= '0' && d <= '9') {
            int v = d - '0', l = 1, e = i + 2 < w->len ? w->s[i + 2] : 0;
            if (e >= '0' && e <= '9' && v * 10 + e - '0' < nc && v * 10 + e - '0' > 0) { v = v * 10 + e - '0'; l = 2; }
            if (v < 1 || v >= nc) { if (!b16(b, w->s + i, 1)) return 0; continue; }
            i += (u32)l;
            if (cap[2 * v] >= 0 && cap[2 * v + 1] >= cap[2 * v] && !b16(b, s->s + cap[2 * v], (u32)(cap[2 * v + 1] - cap[2 * v]))) return 0;
        } else if (d == '<' && re) {
            char nm[64]; int k = 0; u32 j = i + 2;
            while (j < w->len && w->s[j] != '>' && k < 63) nm[k++] = (char)w->s[j++];
            nm[k] = 0;
            if (j >= w->len) { if (!b16(b, w->s + i, 1)) return 0; continue; }
            for (int q = 1; q < nc; q++) { const char *n = re_group_name(re, q); if (n && !strcmp(n, nm) && cap[2 * q] >= 0 && !b16(b, s->s + cap[2 * q], (u32)(cap[2 * q + 1] - cap[2 * q]))) return 0; }
            i = j;
        } else if (!b16(b, w->s + i, 1)) return 0;
    }
    return 1;
}
F(str_replace)                                               /* 1: replaceAll */
{
    UNUSED;
    THISSTR;
    JV pat = ARG(0), with = ARG(1);
    if (!is_callable(with)) { with = to_str(rt, with); CHECK(with); flat(rt, STR(with)); }
    B16 b = { NULL, 0, 0, rt };
    if (is_cls(pat, O_REGEX)) {
        JObj *o = OBJ(pat);
        Regex *re = o->u;
        int glob = re_flag(re, 'g') != 0, at = 0, last = 0, r = 0;
        if (magic && !glob) return TYPE_ERR("replaceAll needs a regular expression with the g flag");
        CAPS(re);
        double li = 0;
        if (!glob && re_flag(re, 'y')) { CHECK(last_index(rt, o, &li)); at = (int)li; }
        while (at <= (int)s->len && (r = re_exec(rt, re, s->s, (int)s->len, at, cap)) > 0) {
            if (!b16(&b, s->s + last, (u32)(cap[0] - last)) || !put_repl(rt, &b, s, cap, re_ncap(re), re, with)) { r = -1; break; }
            last = cap[1];
            at = cap[1] > cap[0] ? cap[1] : cap[1] + 1;
            if (!glob) break;
        }
        wf(rt->m, cap);
        if (r < 0) { wf(rt->m, b.p); return EXC; }
        if (glob) set_key(rt, pat, rt->atom[A_lastIndex], mk_num(0), 0);
        if (last == 0 && !b.n && !b.p) return mk_str(s);
        if (!b16(&b, s->s + last, s->len - (u32)last)) { wf(rt->m, b.p); return EXC; }
    } else {
        SARG(w, pat);
        int at = 0, last = 0, hit = 0;
        while ((at = find16(s->s, (int)s->len, w->s, (int)w->len, at)) >= 0) {
            int cap[2] = { at, at + (int)w->len };
            hit = 1;
            if (!b16(&b, s->s + last, (u32)(at - last)) || !put_repl(rt, &b, s, cap, 1, NULL, with) || tick(rt)) { wf(rt->m, b.p); return EXC; }
            last = cap[1];
            at = w->len ? cap[1] : at + 1;
            if (!magic || at > (int)s->len) break;
        }
        if (!hit) return mk_str(s);
        if (!b16(&b, s->s + last, s->len - (u32)last)) { wf(rt->m, b.p); return EXC; }
    }
    JV r = str_u16(rt, b.p, (int)b.n);
    wf(rt->m, b.p);
    return r;
}
F(str_split)
{
    UNUSED;
    THISSTR;
    JV sep = ARG(0);
    double lim = 4294967295.0;
    JObj *a = new_array(rt, 0);
    if (!is_undef(ARG(1))) { DBL(d, argv[1]); lim = (u32)to_i32(d); }
    if (lim == 0) return mk_obj(a);
    if (is_undef(sep)) { arr_push(rt, a, mk_str(s)); return mk_obj(a); }
    int n = (int)s->len, last = 0;
    if (is_cls(sep, O_REGEX)) {
        Regex *re = OBJ(sep)->u;
        CAPS(re);
        int at = 0, r = 0;
        if (!n) { r = re_exec(rt, re, s->s, 0, 0, cap); wf(rt->m, cap); if (r < 0) return EXC; if (!r) arr_push(rt, a, mk_str(s)); return mk_obj(a); }
        while (at < n && (r = re_exec(rt, re, s->s, n, at, cap)) > 0) {
            if (cap[1] == cap[0] && (cap[0] >= n || cap[0] == last)) { at = (cap[0] > at ? cap[0] : at) + 1; if (cap[0] != last || cap[0] >= n) { if (cap[0] >= n) break; } continue; }
            arr_push(rt, a, str_u16(rt, s->s + last, cap[0] - last));
            if (a->alen >= lim) { wf(rt->m, cap); return mk_obj(a); }
            for (int i = 1; i < re_ncap(re); i++) { arr_push(rt, a, cap[2 * i] < 0 ? UNDEF : str_u16(rt, s->s + cap[2 * i], cap[2 * i + 1] - cap[2 * i])); if (a->alen >= lim) { wf(rt->m, cap); return mk_obj(a); } }
            last = cap[1]; at = cap[1] > cap[0] ? cap[1] : cap[1] + 1;
        }
        wf(rt->m, cap);
        if (r < 0) return EXC;
        arr_push(rt, a, str_u16(rt, s->s + last, n - last));
        return mk_obj(a);
    }
    SARG(w, sep);
    if (!w->len) { for (int i = 0; i < n && i < lim; i++) CHECK(arr_push(rt, a, str_u16(rt, s->s + i, 1))); return mk_obj(a); }
    for (int at; (at = find16(s->s, n, w->s, (int)w->len, last)) >= 0; last = at + (int)w->len) { CHECK(arr_push(rt, a, str_u16(rt, s->s + last, at - last))); if (a->alen >= lim) return mk_obj(a); }
    arr_push(rt, a, str_u16(rt, s->s + last, n - last));
    return mk_obj(a);
}

/* ==== Number, Boolean, Symbol, Math ============================================================================== */
static JV this_num(RT *rt, JV v) { if (is_num(v)) return v; if (is_cls(v, O_NUM)) return OBJ(v)->v; return TYPE_ERR("Not a number"); }
F(num_ctor) { UNUSED; JV nt = rt->newt; double d = 0; if (argc) { DBL(q, argv[0]); d = q; } if (!is_obj(nt)) return mk_num(d); JObj *o = new_obj(rt, O_NUM, proto_for(rt, nt, PR_NUMBER)); o->v = mk_num(d); return mk_obj(o); }
F(num_tostring) { UNUSED; JV v = this_num(rt, self); CHECK(v); double r = 10; if (!is_undef(ARG(0))) { INT_(q, argv[0]); r = q; } if (r < 2 || r > 36) return RANGE_ERR("The radix must be between 2 and 36"); return num_to_str(rt, num_of(v), (int)r); }
F(num_valueof) { UNUSED; return this_num(rt, self); }
F(num_fixed)                                                 /* 0 toFixed, 1 toPrecision, 2 toExponential */
{
    UNUSED;
    JV v = this_num(rt, self);
    CHECK(v);
    INT_(d, ARG(0));
    double x = num_of(v);
    char b[500];
    if (magic == 1 && is_undef(ARG(0))) return num_to_str(rt, x, 10);
    if (x != x || isinf(x)) return num_to_str(rt, x, 10);
    if (d < (magic == 1) || d > 100) return RANGE_ERR("The number of digits is out of range");
    if (magic == 0) { if (fabs(x) >= 1e21) return num_to_str(rt, x, 10); double q = pow(10, d), y = fabs(x) * q; if (d <= 15 && y < 9e15 && fabs(y - floor(y) - .5) < 1e-9 * (y > 1 ? y : 1) && fabs(x) * q - floor(y) >= .5) x = (x < 0 ? -1 : 1) * (floor(y) + 1) / q; snprintf(b, sizeof b, "%.*f", (int)d, x); if (b[0] == '-') { int z = 1; for (char *c = b + 1; *c; c++) z &= *c == '0' || *c == '.'; if (z) return str_c(rt, b + 1); } return str_c(rt, b); }
    if (magic == 2) { if (is_undef(ARG(0))) d = 6; snprintf(b, sizeof b, "%.*e", (int)d, x); }
    else { int e = x == 0 ? 0 : (int)floor(log10(fabs(x))); char t[200]; snprintf(t, sizeof t, "%.*e", (int)d - 1, x); char *q = strchr(t, 'e'); if (q) e = atoi(q + 1); if (e < -6 || e >= d) snprintf(b, sizeof b, "%s", t); else { snprintf(b, sizeof b, "%.*f", (int)fmax(0, d - 1 - e), x); return str_c(rt, b); } }
    char *e = strchr(b, 'e');                                /* 1.5e+01 -> 1.5e+1 */
    if (e) { int k = atoi(e + 1); snprintf(e, 12, "e%c%d", k < 0 ? '-' : '+', abs(k)); }
    return str_c(rt, b);
}
F(num_locale)
{
    UNUSED;
    JV v = this_num(rt, self);
    CHECK(v);
    double x = num_of(v);
    if (x != x || isinf(x) || fabs(x) >= 1e21) return num_to_str(rt, x, 10);
    int lo = 0, hi = 3;
    if (is_obj(ARG(1))) { JV a = get_c(rt, argv[1], "minimumFractionDigits"), z = get_c(rt, argv[1], "maximumFractionDigits"); CHECK(a); CHECK(z); if (is_num(a)) lo = (int)fmin(20, fmax(0, num_of(a))); if (is_num(z)) hi = (int)fmin(20, fmax(0, num_of(z))); if (hi < lo) hi = lo; }
    char b[80], o[120];
    snprintf(b, sizeof b, "%.*f", hi, fabs(x));
    char *dot = strchr(b, '.');
    int il = dot ? (int)(dot - b) : (int)strlen(b), k = 0;
    if (dot) { int l = (int)strlen(b); while (l > il + 1 + lo && b[l - 1] == '0') b[--l] = 0; if (b[l - 1] == '.') b[l - 1] = 0; }
    if (x < 0) o[k++] = '-';
    for (int i = 0; i < il; i++) { if (i && (il - i) % 3 == 0) o[k++] = ','; o[k++] = b[i]; }
    snprintf(o + k, sizeof o - (size_t)k, "%s", b + il);
    return str_c(rt, o);
}
F(num_is) { UNUSED; if (!is_num(ARG(0))) return JFALSE; double d = num_of(argv[0]); switch (magic) { case 0: return mk_bool(d != d); case 1: return mk_bool(d == d && !isinf(d)); case 2: return mk_bool(d == d && !isinf(d) && d == trunc(d)); } return mk_bool(d == trunc(d) && fabs(d) <= 9007199254740991.0); }
F(g_isnan) { UNUSED; DBL(d, ARG(0)); return mk_bool(magic ? d == d && !isinf(d) : d != d); }
F(g_parseint)
{
    UNUSED;
    if (is_num(ARG(0)) && is_undef(ARG(1))) { double d = num_of(argv[0]); if (d == trunc(d) && fabs(d) < 1e15) return argv[0]; }
    SARG(s, ARG(0));
    DBL(rd, ARG(1));
    int r = to_i32(rd), neg = 0, any = 0;
    u32 i = 0;
    double v = 0;
    while (i < s->len && sp16(s->s[i])) i++;
    if (i < s->len && (s->s[i] == '+' || s->s[i] == '-')) neg = s->s[i++] == '-';
    if ((r == 0 || r == 16) && i + 1 < s->len && s->s[i] == '0' && (s->s[i + 1] | 32) == 'x') { i += 2; r = 16; }
    if (!r) r = 10;
    if (r < 2 || r > 36) return mk_num(NAN);
    for (; i < s->len; i++) { int c = s->s[i], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'z' ? (c | 32) - 'a' + 10 : 99; if (d >= r) break; v = v * r + d; any = 1; }
    return mk_num(any ? (neg ? -v : v) : NAN);
}
F(g_parsefloat)
{
    UNUSED;
    if (is_num(ARG(0))) return argv[0];
    SARG(s, ARG(0));
    char b[400];
    int n = 0, dot = 0, ex = 0, dig = 0;
    u32 i = 0;
    while (i < s->len && sp16(s->s[i])) i++;
    u32 st = i;
    for (; i < s->len && n < 390; i++) {
        int c = s->s[i];
        if (c >= '0' && c <= '9') dig = 1; else if (c == '.' && !dot && !ex) dot = 1; else if ((c == 'e' || c == 'E') && dig && !ex && i + 1 < s->len && ((s->s[i + 1] >= '0' && s->s[i + 1] <= '9') || ((s->s[i + 1] == '-' || s->s[i + 1] == '+') && i + 2 < s->len && s->s[i + 2] >= '0' && s->s[i + 2] <= '9'))) ex = 1;
        else if ((c == '+' || c == '-') && (i == st || (b[n - 1] | 32) == 'e')) {} else break;
        b[n++] = (char)c;
    }
    b[n] = 0;
    if (!dig) { static const char inf[] = "Infinity"; u32 q = st + (st < s->len && (s->s[st] == '-' || s->s[st] == '+')), k = 0; while (k < 8 && q + k < s->len && s->s[q + k] == inf[k]) k++; return mk_num(k == 8 ? (s->s[st] == '-' ? -INFINITY : INFINITY) : NAN); }
    return mk_num(strtod(b, NULL));
}
F(bool_ctor) { UNUSED; JV v = mk_bool(to_bool(rt, ARG(0))); if (!is_obj(rt->newt)) return v; JObj *o = new_obj(rt, O_BOOL, proto_for(rt, rt->newt, PR_BOOLEAN)); o->v = v; return mk_obj(o); }
F(bool_tostring) { UNUSED; JV v = is_cls(self, O_BOOL) ? OBJ(self)->v : self; if (TAG(v) != T_BOOL) return TYPE_ERR("Not a boolean"); return magic ? v : to_str(rt, v); }
F(sym_ctor) { UNUSED; if (is_obj(rt->newt)) return TYPE_ERR("Symbol is not a constructor"); JV s = sym_new(rt, NULL); if (!is_undef(ARG(0))) { JV d = to_str(rt, argv[0]); CHECK(d); ((JSym *)PTR(s))->desc = STR(d); } return s; }
F(sym_for) { UNUSED; JV k = to_str(rt, ARG(0)); CHECK(k); k = mk_str(intern(rt, STR(k))); if (!rt->symreg) rt->symreg = new_obj(rt, O_OBJECT, NULL); Prop *p = find_own(rt, rt->symreg, k); if (p) return p->v; JV s = sym_new(rt, NULL); ((JSym *)PTR(s))->desc = STR(k); add_prop(rt, rt->symreg, k, s, PF_ALL); return s; }
F(sym_keyfor) { UNUSED; if (is_sym(ARG(0)) && rt->symreg) for (u32 i = 0; i < rt->symreg->np; i++) if (rt->symreg->props[i].v == argv[0]) return rt->symreg->props[i].key; return UNDEF; }
F(sym_tostring) { UNUSED; JV v = is_cls(self, O_SYMBOL) ? OBJ(self)->v : self; if (!is_sym(v)) return TYPE_ERR("Not a symbol"); if (magic == 1) return v; JStr *d = ((JSym *)PTR(v))->desc; if (magic == 2) return d ? mk_str(d) : UNDEF; JV r = str_cat(rt, str_c(rt, "Symbol("), d ? mk_str(d) : rt->atom[A_empty]); CHECK(r); return str_cat(rt, r, rt->small[')']); }
static double rnd(RT *rt) { u64 a = rt->rnd[0], b = rt->rnd[1]; rt->rnd[0] = b; a ^= a << 23; rt->rnd[1] = a ^ b ^ (a >> 17) ^ (b >> 26); return (double)((rt->rnd[1] + b) >> 11) / 9007199254740992.0; }
F(math1)
{
    UNUSED;
    DBL(x, ARG(0));
    switch (magic) {
    case 0: x = fabs(x); break; case 1: x = floor(x); break; case 2: x = ceil(x); break; case 3: x = x == x && fabs(x) < 4503599627370496.0 ? copysign(floor(x + .5), x) : x; if (x == 0 && num_of(mk_num(x)) == 0) {} break; case 4: x = trunc(x); break; case 5: x = sqrt(x); break; case 6: x = sin(x); break; case 7: x = cos(x); break; case 8: x = tan(x); break;
    case 9: x = asin(x); break; case 10: x = acos(x); break; case 11: x = atan(x); break; case 12: x = exp(x); break; case 13: x = log(x); break; case 14: x = log2(x); break; case 15: x = log10(x); break; case 16: { double q = cbrt(x), z = floor(q + .5); x = z * z * z == x ? z : q; break; } case 17: x = x > 0 ? 1 : x < 0 ? -1 : x; break;
    case 18: x = (float)x; break; case 19: x = sinh(x); break; case 20: x = cosh(x); break; case 21: x = tanh(x); break; case 22: x = expm1(x); break; case 23: x = log1p(x); break; case 24: x = asinh(x); break; case 25: x = acosh(x); break; case 26: x = atanh(x); break; case 27: { u32 v = (u32)to_i32(x); x = v ? __builtin_clz(v) : 32; break; }
    }
    return mk_num(x);
}
F(math_pow) { UNUSED; DBL(x, ARG(0)); DBL(y, ARG(1)); if (magic == 1) return mk_num(atan2(x, y)); if (magic == 2) return mk_num((double)(s32)((u32)to_i32(x) * (u32)to_i32(y))); return mk_num(y != y || (fabs(x) == 1 && isinf(y)) ? NAN : pow(x, y)); }
F(math_max) { UNUSED; double r = magic ? -INFINITY : INFINITY; for (int i = 0; i < argc; i++) { DBL(d, argv[i]); if (d != d || r != r) r = NAN; else if (magic ? d > r || (d == 0 && r == 0 && !signbit(d)) : d < r || (d == 0 && r == 0 && signbit(d))) r = d; } return mk_num(r); }
F(math_hypot) { UNUSED; double r = 0; for (int i = 0; i < argc; i++) { DBL(d, argv[i]); r = hypot(r, d); } return mk_num(r); }
F(math_random) { UNUSED; return mk_num(rnd(rt)); }

/* ==== Date ============================================================================================================ */
static double days_civil(double y, double m) { y += floor(m / 12); m = fmod(m, 12); if (m < 0) m += 12; double a = m < 2 ? y - 1 : y, era = floor(a / 400), yoe = a - era * 400, mp = fmod(m + 10, 12), doy = floor((153 * mp + 2) / 5), doe = yoe * 365 + floor(yoe / 4) - floor(yoe / 100) + doy; return era * 146097 + doe - 719468; }
static double mk_time(double y, double mo, double d, double h, double mi, double s, double ms) { double t = (days_civil(trunc(y), trunc(mo)) + trunc(d) - 1) * 864e5 + trunc(h) * 36e5 + trunc(mi) * 6e4 + trunc(s) * 1e3 + trunc(ms); return fabs(t) <= 8.64e15 ? t + 0 : NAN; }
typedef struct { int y, mo, d, h, mi, s, ms, wd; } Civ;
static Civ civ(double t) { Civ c; double z = floor(t / 864e5), r = t - z * 864e5; c.wd = (int)fmod(fmod(z + 4, 7) + 7, 7); z += 719468; double era = floor(z / 146097), doe = z - era * 146097, yoe = floor((doe - floor(doe / 1460) + floor(doe / 36524) - floor(doe / 146096)) / 365), doy = doe - (365 * yoe + floor(yoe / 4) - floor(yoe / 100)), mp = floor((5 * doy + 2) / 153); c.d = (int)(doy - floor((153 * mp + 2) / 5) + 1); c.mo = (int)(mp < 10 ? mp + 2 : mp - 10); c.y = (int)(yoe + era * 400 + (c.mo < 2)); c.h = (int)(r / 36e5); r -= c.h * 36e5; c.mi = (int)(r / 6e4); r -= c.mi * 6e4; c.s = (int)(r / 1e3); c.ms = (int)(r - c.s * 1e3); return c; }
static double tz(RT *rt, double utc) { Page *p = rt->pg; return p->host.tz_minutes && utc == utc ? p->host.tz_minutes(p->host.ctx, utc) * 6e4 : 0; }
static double to_utc(RT *rt, double local) { return local - tz(rt, local - tz(rt, local)); }
static const char mon_[] = "JanFebMarAprMayJunJulAugSepOctNovDec", day_[] = "SunMonTueWedThuFriSat";
static double parse_date(RT *rt, JStr *s)
{
    char b[80];
    int n = 0;
    double v[7] = { NAN, 1, 1, 0, 0, 0, 0 };
    for (u32 i = 0; i < s->len && n < 79; i++) b[n++] = s->s[i] < 128 ? (char)s->s[i] : ' ';
    b[n] = 0;
    const char *p = b;
    while (*p == ' ') p++;
    int y, m = 1, d = 1, k = 0;
    if ((*p == '+' || *p == '-' || (*p >= '0' && *p <= '9')) && (sscanf(p, "%d-%2d-%2d%n", &y, &m, &d, &k) >= 3 || (m = d = 1, k = 0, sscanf(p, "%4d-%2d%n", &y, &m, &k) >= 2) || (m = 1, k = 0, sscanf(p, "%4d%n", &y, &k) == 1 && (p[k] == 0 || p[k] == 'T') && k == 4))) {      /* ISO 8601 */
        int h = 0, mi = 0, sec = 0, q = 0, date_only = 1;
        double ms = 0, off = 0;
        p += k;
        if ((*p == 'T' || *p == 't' || *p == ' ') && sscanf(p + 1, "%2d:%2d%n", &h, &mi, &q) >= 2) {
            date_only = 0;
            p += 1 + q; q = 0;
            if (*p == ':' && sscanf(p + 1, "%2d%n", &sec, &q) == 1) { p += 1 + q; if (*p == '.') { double f = .1; for (p++; *p >= '0' && *p <= '9'; p++, f /= 10) ms += (*p - '0') * f; ms = floor(ms * 1000 + 1e-6); } }
        }
        while (*p == ' ') p++;
        double t = mk_time(y, m - 1, d, h, mi, sec, ms);
        if (m < 1 || m > 12 || d < 1 || d > 31 || h > 24 || mi > 59 || sec > 59) return NAN;
        if (*p == 'Z' || *p == 'z') return p[1] ? NAN : t;
        if (*p == '+' || *p == '-') { int oh = 0, om = 0; if (sscanf(p + 1, "%2d:%2d", &oh, &om) < 1) return NAN; if (!strchr(p, ':') && strlen(p + 1) == 4) sscanf(p + 1, "%2d%2d", &oh, &om); off = (oh * 60 + om) * 6e4 * (*p == '-' ? -1 : 1); return t - off; }
        if (*p) return NAN;
        return date_only ? t : to_utc(rt, t);
    }
    /* "Tue, 01 Jan 2030 10:00:00 GMT", "Jan 1, 2030 10:00", "1/2/2030" */
    int mo = -1, nums = 0, utc = 0, pm = 0;
    double num[3], off = 0;
    for (p = b; *p; ) {
        if (((*p | 32) >= 'a' && (*p | 32) <= 'z')) {
            const char *e = p;
            while ((*e | 32) >= 'a' && (*e | 32) <= 'z') e++;
            int l = (int)(e - p);
            if (l >= 3) for (int i = 0; i < 12; i++) if (ieqn(p, mon_ + 3 * i, 3)) mo = i;
            if ((l == 3 && (ieqn(p, "gmt", 3) || ieqn(p, "utc", 3))) || (l == 1 && (*p | 32) == 'z')) utc = 1;
            if (l == 2 && (p[1] | 32) == 'm') pm = (*p | 32) == 'p' ? 1 : 2;
            p = e;
        } else if (*p >= '0' && *p <= '9') {
            int h, mi, sec = 0, q = 0;
            if (sscanf(p, "%d:%2d%n", &h, &mi, &q) >= 2 && q) { p += q; if (*p == ':' && sscanf(p + 1, "%2d%n", &sec, &q) == 1) p += 1 + q; v[3] = h; v[4] = mi; v[5] = sec; continue; }
            char *e;
            double x = strtod(p, &e);
            if (nums < 3) num[nums++] = x;
            p = e > p ? e : p + 1;
        } else if ((*p == '+' || *p == '-') && utc && p[1] >= '0' && p[1] <= '9') { int o = atoi(p + 1); off = (o / 100 * 60 + o % 100) * 6e4 * (*p == '-' ? -1 : 1); p++; while (*p >= '0' && *p <= '9') p++; }
        else if (*p == '(') break;
        else p++;
    }
    if (mo >= 0 && nums >= 2) { v[1] = mo; if (num[0] > 31) { v[0] = num[0]; v[2] = num[1]; } else { v[2] = num[0]; v[0] = num[1]; } }
    else if (mo < 0 && nums == 3) { if (num[0] > 31) { v[0] = num[0]; v[1] = num[1] - 1; v[2] = num[2]; } else { v[1] = num[0] - 1; v[2] = num[1]; v[0] = num[2]; } }
    else return NAN;
    if (v[0] < 50) v[0] += 2000; else if (v[0] < 100) v[0] += 1900;
    if (pm == 1 && v[3] < 12) v[3] += 12;
    if (pm == 2 && v[3] == 12) v[3] = 0;
    double t = mk_time(v[0], v[1], v[2], v[3], v[4], v[5], 0);
    return utc ? t - off : to_utc(rt, t);
}
static JV date_str(RT *rt, double t, int kind)               /* 0 toString, 1 date, 2 time, 3 UTC, 4 ISO, 5 locale, 6 locale date, 7 locale time */
{
    char b[120];
    if (t != t) return kind == 4 ? RANGE_ERR("Invalid time value") : str_c(rt, "Invalid Date");
    double off = kind == 3 || kind == 4 ? 0 : tz(rt, t);
    Civ c = civ(t + off);
    int om = (int)(off / 6e4), ao = abs(om);
    switch (kind) {
    case 0: snprintf(b, sizeof b, "%.3s %.3s %02d %04d %02d:%02d:%02d GMT%c%02d%02d", day_ + 3 * c.wd, mon_ + 3 * c.mo, c.d, c.y, c.h, c.mi, c.s, om < 0 ? '-' : '+', ao / 60, ao % 60); break;
    case 1: snprintf(b, sizeof b, "%.3s %.3s %02d %04d", day_ + 3 * c.wd, mon_ + 3 * c.mo, c.d, c.y); break;
    case 2: snprintf(b, sizeof b, "%02d:%02d:%02d GMT%c%02d%02d", c.h, c.mi, c.s, om < 0 ? '-' : '+', ao / 60, ao % 60); break;
    case 3: snprintf(b, sizeof b, "%.3s, %02d %.3s %04d %02d:%02d:%02d GMT", day_ + 3 * c.wd, c.d, mon_ + 3 * c.mo, c.y, c.h, c.mi, c.s); break;
    case 4: if (c.y < 0 || c.y > 9999) snprintf(b, sizeof b, "%c%06d-%02d-%02dT%02d:%02d:%02d.%03dZ", c.y < 0 ? '-' : '+', abs(c.y), c.mo + 1, c.d, c.h, c.mi, c.s, c.ms); else snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", c.y, c.mo + 1, c.d, c.h, c.mi, c.s, c.ms); break;
    case 5: snprintf(b, sizeof b, "%d/%d/%d, %d:%02d:%02d %s", c.mo + 1, c.d, c.y, c.h % 12 ? c.h % 12 : 12, c.mi, c.s, c.h < 12 ? "AM" : "PM"); break;
    case 6: snprintf(b, sizeof b, "%d/%d/%d", c.mo + 1, c.d, c.y); break;
    default: snprintf(b, sizeof b, "%d:%02d:%02d %s", c.h % 12 ? c.h % 12 : 12, c.mi, c.s, c.h < 12 ? "AM" : "PM");
    }
    return str_c(rt, b);
}
static double now_ms(RT *rt) { return floor(rt->pg->host.wall(rt->pg->host.ctx)); }
static JV date_args(RT *rt, int argc, JV *argv, double *t) { double v[7] = { NAN, 0, 1, 0, 0, 0, 0 }; for (int i = 0; i < 7 && i < argc; i++) { DBL(d, argv[i]); v[i] = d; } if (v[0] >= 0 && v[0] <= 99) v[0] += 1900; for (int i = 0; i < 7; i++) if (v[i] != v[i] || isinf(v[i]) || fabs(v[i]) > 1e15) { *t = NAN; return UNDEF; } *t = mk_time(v[0], v[1], v[2], v[3], v[4], v[5], v[6]); return UNDEF; }
F(date_ctor)
{
    UNUSED;
    JV nt = rt->newt;
    if (!is_obj(nt)) return date_str(rt, now_ms(rt), 0);
    double t;
    if (!argc) t = now_ms(rt);
    else if (argc == 1) { JV v = is_cls(argv[0], O_DATE) ? OBJ(argv[0])->v : to_prim(rt, argv[0], 0); CHECK(v); if (is_str(v)) t = parse_date(rt, flat(rt, STR(v))); else { DBL(d, v); t = fabs(d) <= 8.64e15 ? trunc(d) : NAN; } }
    else { CHECK(date_args(rt, argc, argv, &t)); if (t == t) t = to_utc(rt, t); }
    JObj *o = new_obj(rt, O_DATE, proto_for(rt, nt, PR_DATE));
    o->v = mk_num(t);
    return mk_obj(o);
}
F(date_static) { UNUSED; double t; if (magic == 0) return mk_num(now_ms(rt)); if (magic == 1) { SARG(s, ARG(0)); return mk_num(parse_date(rt, s)); } CHECK(date_args(rt, argc, argv, &t)); return mk_num(t); }
#define THISDATE if (!is_cls(self, O_DATE)) return TYPE_ERR("Not a date"); double t = num_of(OBJ(self)->v)
F(date_get) { UNUSED; THISDATE; int utc = magic & 16, w = magic & 15; if (w == 8) return mk_num(t); if (t != t) return mk_num(NAN); if (w == 9) return mk_num(-tz(rt, t) / 6e4); Civ c = civ(utc ? t : t + tz(rt, t)); switch (w) { case 0: return mk_num(c.y); case 1: return mk_num(c.mo); case 2: return mk_num(c.d); case 3: return mk_num(c.h); case 4: return mk_num(c.mi); case 5: return mk_num(c.s); case 6: return mk_num(c.ms); case 7: return mk_num(c.wd); } return mk_num(c.y - 1900); }
F(date_set)
{
    UNUSED;
    THISDATE;
    int utc = magic & 16, w = magic & 15;
    if (w == 8) { DBL(d, ARG(0)); return OBJ(self)->v = mk_num(fabs(d) <= 8.64e15 ? trunc(d) : NAN); }
    if (t != t) { if (w) return mk_num(NAN); t = 0; }
    Civ c = civ(utc ? t : t + tz(rt, t));
    double v[7] = { c.y, c.mo, c.d, c.h, c.mi, c.s, c.ms };
    int last = w == 0 ? 2 : w == 1 ? 2 : w == 2 ? 2 : 6;
    for (int i = 0; w + i <= last && i < imax(argc, 1); i++) { DBL(d, ARG(i)); v[w + i] = d; }
    for (int i = 0; i < 7; i++) if (v[i] != v[i] || fabs(v[i]) > 1e15) return OBJ(self)->v = mk_num(NAN);
    t = mk_time(v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    return OBJ(self)->v = mk_num(utc || t != t ? t : to_utc(rt, t));
}
F(date_tostring)
{
    UNUSED;
    THISDATE;
    if (magic >= 5 && is_obj(ARG(1)) && t == t) {              /* the options people use: month, year, day, weekday as words or numbers */
        JV o = argv[1], w = get_c(rt, o, "weekday"), m = get_c(rt, o, "month"), d = get_c(rt, o, "day"), y = get_c(rt, o, "year"), h = get_c(rt, o, "hour");
        if (is_str(w) || is_str(m) || is_str(d) || is_str(y) || is_str(h)) {
            static const char *const mo[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" }, *const da[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
            Civ c = civ(t + tz(rt, t));
            Buf b = { rt->m, NULL, 0, 0 };
            char *ms = is_str(m) ? to_u8(rt, m, NULL) : NULL, *ws = is_str(w) ? to_u8(rt, w, NULL) : NULL;
            if (ws) { if (ws[0] == 'l') bstr(&b, da[c.wd]); else bput(&b, da[c.wd], 3); if (ms || is_str(d)) bstr(&b, ", "); }
            if (ms && (ms[0] == 'l' || ms[0] == 's')) { if (ms[0] == 'l') bstr(&b, mo[c.mo]); else bput(&b, mo[c.mo], 3); if (is_str(d)) bfmt(&b, " %d", c.d); if (is_str(y)) bfmt(&b, "%s %d", is_str(d) ? "," : "", c.y); }
            else { if (ms) bfmt(&b, ms[0] == '2' ? "%02d" : "%d", c.mo + 1); if (is_str(d)) bfmt(&b, "%s%d", ms ? "/" : "", c.d); if (is_str(y)) bfmt(&b, "%s%d", ms || is_str(d) ? "/" : "", c.y); }
            if (is_str(h)) bfmt(&b, "%s%d:%02d %s", b.n ? ", " : "", c.h % 12 ? c.h % 12 : 12, c.mi, c.h < 12 ? "AM" : "PM");
            JV r = str_c(rt, bdone(&b));
            wf(rt->m, b.p); wf(rt->m, ms); wf(rt->m, ws);
            return r;
        }
    }
    return date_str(rt, t, magic);
}
F(date_tojson) { UNUSED; if (is_cls(self, O_DATE) && num_of(OBJ(self)->v) != num_of(OBJ(self)->v)) return JNULL; JV f = get_c(rt, self, "toISOString"); CHECK(f); return js_call(rt, f, self, 0, NULL); }
F(date_toprim) { UNUSED; JV h = ARG(0); int s = !(is_str(h) && str_eq(rt, STR(h), STR(rt->atom[A_number]))); for (int i = 0; i < 2; i++) { JV f = get_key(rt, self, rt->atom[s ^ i ? A_toString : A_valueOf]); CHECK(f); if (is_callable(f)) { JV r = js_call(rt, f, self, 0, NULL); CHECK(r); if (!is_obj(r)) return r; } } return TYPE_ERR("Cannot convert the date"); }

/* ==== Error ================================================================================================================ */
void js_err_stack(RT *rt, JObj *e);
F(err_ctor) { UNUSED; JObj *e = new_obj(rt, O_ERROR, is_obj(rt->newt) ? proto_for(rt, rt->newt, magic) : rt->proto[magic]); if (magic == PR_AGGREGATEERROR) { JV x = ARG(0); JV l = arr_from(rt, UNDEF, 1, &x, 0); CHECK(l); def(rt, e, "errors", l, PF_W | PF_C); argv++; argc--; } if (!is_undef(ARG(0))) { JV m = to_str(rt, argv[0]); CHECK(m); def(rt, e, "message", m, PF_W | PF_C); } if (is_obj(ARG(1)) && has_key(rt, OBJ(argv[1]), rt->atom[A_cause]) > 0) def(rt, e, "cause", get_key(rt, argv[1], rt->atom[A_cause]), PF_W | PF_C); js_err_stack(rt, e); return mk_obj(e); }
F(err_tostring) { UNUSED; if (!is_obj(self)) return TYPE_ERR("Not an object"); JV n = get_c(rt, self, "name"), m = get_c(rt, self, "message"); CHECK(n); CHECK(m); n = is_undef(n) ? str_c(rt, "Error") : to_str(rt, n); CHECK(n); m = is_undef(m) ? rt->atom[A_empty] : to_str(rt, m); CHECK(m); if (!STR(n)->len) return m; if (!STR(m)->len) return n; JV r = str_cat(rt, n, str_c(rt, ": ")); CHECK(r); return str_cat(rt, r, m); }
F(err_capture) { UNUSED; if (is_obj(ARG(0))) js_err_stack(rt, OBJ(argv[0])); return UNDEF; }

/* ==== JSON ==================================================================================================================== */
typedef struct { RT *rt; const u16 *s; int n, at; } Jp;
static void jws(Jp *p) { while (p->at < p->n && (p->s[p->at] == ' ' || p->s[p->at] == '\n' || p->s[p->at] == '\r' || p->s[p->at] == '\t')) p->at++; }
static JV jbad(Jp *p) { RT *rt = p->rt; if (p->at >= p->n) return throw_err(rt, PR_SYNTAXERROR, "Unexpected end of JSON input"); return throw_err(rt, PR_SYNTAXERROR, "Unexpected token in JSON at position %d", p->at); }
static JV jstr(Jp *p)
{
    RT *rt = p->rt;
    int b = ++p->at, esc = 0;
    while (p->at < p->n && p->s[p->at] != '"') { if (p->s[p->at] < 32) return jbad(p); if (p->s[p->at] == '\\') { esc = 1; p->at++; } p->at++; }
    if (p->at >= p->n) { p->at = p->n; return jbad(p); }
    int e = p->at++;
    if (!esc) return str_u16(rt, p->s + b, e - b);
    u16 *o = wa(rt->m, (size_t)(e - b + 1) * 2);
    int k = 0;
    for (int i = b; i < e; i++) {
        int c = p->s[i];
        if (c == '\\') {
            c = p->s[++i];
            switch (c) {
            case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break; case 'b': c = 8; break; case 'f': c = 12; break; case '"': case '\\': case '/': break;
            case 'u': { int v = 0; for (int q = 0; q < 4; q++) { int h = i + 1 < e ? p->s[++i] : 0; h = h >= '0' && h <= '9' ? h - '0' : (h | 32) >= 'a' && (h | 32) <= 'f' ? (h | 32) - 'a' + 10 : -1; if (h < 0) { wf(rt->m, o); p->at = i; return jbad(p); } v = v * 16 + h; } c = v; break; }
            default: wf(rt->m, o); p->at = i; return jbad(p);
            }
        }
        o[k++] = (u16)c;
    }
    JV r = str_u16(rt, o, k);
    wf(rt->m, o);
    return r;
}
static JV jval(Jp *p)
{
    RT *rt = p->rt;
    if (!stack_ok(rt->m)) return RANGE_ERR("The JSON is nested too deeply");
    jws(p);
    if (p->at >= p->n) return jbad(p);
    int c = p->s[p->at];
    if (c == '"') return jstr(p);
    if (c == '{') {
        JObj *o = new_plain(rt);
        p->at++; jws(p);
        if (p->at < p->n && p->s[p->at] == '}') { p->at++; return mk_obj(o); }
        for (;;) {
            jws(p);
            if (p->at >= p->n || p->s[p->at] != '"') return jbad(p);
            JV k = jstr(p); CHECK(k);
            k = mk_str(intern(rt, STR(k)));
            jws(p);
            if (p->at >= p->n || p->s[p->at++] != ':') { p->at--; return jbad(p); }
            JV v = jval(p); CHECK(v);
            if (!define_own(rt, o, k, v, PF_ALL)) return EXC;
            jws(p);
            if (p->at < p->n && p->s[p->at] == ',') { p->at++; continue; }
            if (p->at < p->n && p->s[p->at] == '}') { p->at++; return mk_obj(o); }
            return jbad(p);
        }
    }
    if (c == '[') {
        JObj *a = new_array(rt, 0);
        p->at++; jws(p);
        if (p->at < p->n && p->s[p->at] == ']') { p->at++; return mk_obj(a); }
        for (;;) {
            JV v = jval(p); CHECK(v);
            CHECK(arr_push(rt, a, v));
            jws(p);
            if (p->at < p->n && p->s[p->at] == ',') { p->at++; continue; }
            if (p->at < p->n && p->s[p->at] == ']') { p->at++; return mk_obj(a); }
            return jbad(p);
        }
    }
    static const struct { const char *w; int n; JV v; } word[] = { { "true", 4, JTRUE }, { "false", 5, JFALSE }, { "null", 4, JNULL } };
    for (int i = 0; i < 3; i++) if (c == word[i].w[0]) { int k = 0; while (k < word[i].n && p->at + k < p->n && p->s[p->at + k] == word[i].w[k]) k++; if (k < word[i].n) { p->at += k; return jbad(p); } p->at += k; return word[i].v; }
    char b[400];
    int k = 0, st = p->at;
    if (c == '-') b[k++] = (char)p->s[p->at++];
    if (p->at >= p->n || p->s[p->at] < '0' || p->s[p->at] > '9') return jbad(p);
    if (p->s[p->at] == '0' && p->at + 1 < p->n && p->s[p->at + 1] >= '0' && p->s[p->at + 1] <= '9') { p->at++; return jbad(p); }
    for (; p->at < p->n && k < 390; p->at++) { c = p->s[p->at]; if (!((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || ((c == '+' || c == '-') && (b[k - 1] | 32) == 'e'))) break; b[k++] = (char)c; }
    b[k] = 0;
    char *e;
    double d = strtod(b, &e);
    if (*e || b[k - 1] == '.') { p->at = st + (int)(e - b); return jbad(p); }
    return mk_num(d);
}
static JV revive(RT *rt, JV holder, JV key, JV f)
{
    JV v = get_key(rt, holder, key);
    CHECK(v);
    if (!stack_ok(rt->m)) return RANGE_ERR("Too much recursion");
    if (is_obj(v)) {
        JObj *k = own_keys(rt, OBJ(v), 5);
        if (!k) return EXC;
        for (u32 i = 0; i < k->alen; i++) { JV n = revive(rt, v, k->arr[i], f); CHECK(n); if (is_undef(n)) { if (delete_key(rt, OBJ(v), k->arr[i]) < 0) return EXC; } else if (!define_own(rt, OBJ(v), k->arr[i], n, PF_ALL)) return EXC; }
    }
    JV a[2] = { key, v };
    return js_call(rt, f, holder, 2, a);
}
JV js_json_parse(RT *rt, const u16 *s, int n) { Jp p = { rt, s, n, 0 }; JV v = jval(&p); CHECK(v); jws(&p); return p.at < p.n ? jbad(&p) : v; }
F(json_parse) { UNUSED; SARG(s, ARG(0)); JV v = js_json_parse(rt, s->s, (int)s->len); CHECK(v); if (is_callable(ARG(1))) { JObj *h = new_plain(rt); add_prop(rt, h, rt->atom[A_empty], v, PF_ALL); return revive(rt, mk_obj(h), rt->atom[A_empty], argv[1]); } return v; }
typedef struct { RT *rt; B16 b; JV f; JObj *list; u16 gap[10]; int ngap, depth; JObj *path[1000]; } Js;
static int jput(Js *j, const char *s) { u16 t[80]; u32 n = 0; while (s[n]) { t[n] = (u8)s[n]; n++; } return b16(&j->b, t, n); }
static int jquote(Js *j, JStr *s)
{
    s = flat(j->rt, s);
    if (!jput(j, "\"")) return 0;
    for (u32 i = 0, b = 0; i <= s->len; i++) {
        int c = i < s->len ? s->s[i] : -1, lone = c >= 0xD800 && c < 0xE000 && !((c < 0xDC00 && i + 1 < s->len && s->s[i + 1] >= 0xDC00 && s->s[i + 1] < 0xE000) || (c >= 0xDC00 && i && s->s[i - 1] >= 0xD800 && s->s[i - 1] < 0xDC00));
        if (c >= 32 && c != '"' && c != '\\' && !lone) continue;
        if (!b16(&j->b, s->s + b, i - b)) return 0;
        b = i + 1;
        if (c < 0) break;
        char t[8];
        snprintf(t, sizeof t, c == '"' ? "\\\"" : c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : c == 8 ? "\\b" : c == 12 ? "\\f" : "\\u%04x", c);
        if (!jput(j, t)) return 0;
    }
    return jput(j, "\"");
}
static int jindent(Js *j) { if (!j->ngap) return 1; if (!jput(j, "\n")) return 0; for (int i = 0; i < j->depth; i++) if (!b16(&j->b, j->gap, (u32)j->ngap)) return 0; return 1; }
static int jser(Js *j, JV holder, JV key, JV v)               /* 1 written, 0 nothing (undefined), -1 exception */
{
    RT *rt = j->rt;
    if (tick(rt)) return -1;
    if (is_obj(v)) { JV t = get_key(rt, v, rt->atom[A_toJSON]); if (is_exc(t)) return -1; if (is_callable(t)) { v = js_call(rt, t, v, 1, &key); if (is_exc(v)) return -1; } }
    if (!is_undef(j->f)) { JV a[2] = { key, v }; v = js_call(rt, j->f, holder, 2, a); if (is_exc(v)) return -1; }
    if (is_obj(v)) { int c = CLS(OBJ(v)); if (c == O_NUM || c == O_STRING || c == O_BOOL) v = OBJ(v)->v; }
    if (v == JNULL) return jput(j, "null") ? 1 : -1;
    if (TAG(v) == T_BOOL) return jput(j, v == JTRUE ? "true" : "false") ? 1 : -1;
    if (is_num(v)) { double d = num_of(v); if (d != d || isinf(d)) return jput(j, "null") ? 1 : -1; JStr *s = flat(rt, STR(to_str(rt, v))); return b16(&j->b, s->s, s->len) ? 1 : -1; }
    if (is_str(v)) return jquote(j, STR(v)) ? 1 : -1;
    if (!is_obj(v) || is_callable(v)) return 0;
    JObj *o = OBJ(v);
    for (int i = 0; i < j->depth; i++) if (j->path[i] == o) { TYPE_ERR("Converting circular structure to JSON"); return -1; }
    if (j->depth >= 999 || !stack_ok(rt->m)) { RANGE_ERR("The object is nested too deeply"); return -1; }
    int arr = arr_isarray(rt, UNDEF, 1, &v, 0) == JTRUE, any = 0;
    j->path[j->depth++] = o;
    if (!jput(j, arr ? "[" : "{")) return -1;
    if (arr) {
        int ok; double n = len_of(rt, o, &ok);
        if (!ok) return -1;
        for (double i = 0; i < n; i++) { if ((i > 0 && !jput(j, ",")) || !jindent(j)) return -1; JV e = get_elem(rt, v, mk_num(i)); if (is_exc(e)) return -1; int r = jser(j, v, idx_key(rt, (u32)i), e); if (r < 0 || (!r && !jput(j, "null"))) return -1; any = 1; }
    } else {
        JObj *k = j->list ? j->list : own_keys(rt, o, 5);
        if (!k) return -1;
        for (u32 i = 0; i < k->alen; i++) {
            JV e = get_from(rt, o, k->arr[i], v);
            if (is_exc(e)) return -1;
            u32 at = j->b.n;
            if ((any && !jput(j, ",")) || !jindent(j) || !jquote(j, STR(k->arr[i])) || !jput(j, j->ngap ? ": " : ":")) return -1;
            int r = jser(j, v, k->arr[i], e);
            if (r < 0) return -1;
            if (r) any = 1; else j->b.n = at;
        }
    }
    j->depth--;
    if (any && !jindent(j)) return -1;
    return jput(j, arr ? "]" : "}") ? 1 : -1;
}
JV js_json_text(RT *rt, JV v, JV f, JV space)
{
    Js *j = wa(rt->m, sizeof *j);
    j->rt = rt; j->b.rt = rt; j->f = is_callable(f) ? f : UNDEF;
    if (is_cls(f, O_ARRAY)) { j->list = new_array(rt, 0); for (u32 i = 0; i < OBJ(f)->alen; i++) { JV k = get_idx(rt, f, i); if (is_str(k) || is_num(k)) { k = to_key(rt, k); arr_push(rt, j->list, k); } } }
    if (is_num(space)) { int n = (int)fmin(10, fmax(0, num_of(space))); for (int i = 0; i < n; i++) j->gap[j->ngap++] = ' '; }
    else if (is_str(space)) { JStr *s = flat(rt, STR(space)); for (u32 i = 0; i < s->len && i < 10; i++) j->gap[j->ngap++] = s->s[i]; }
    JObj *h = new_plain(rt);
    add_prop(rt, h, rt->atom[A_empty], v, PF_ALL);
    volatile JV keep = j->list ? mk_obj(j->list) : UNDEF;     /* (j is not on the C stack) */
    int r = jser(j, mk_obj(h), rt->atom[A_empty], v);
    (void)keep;
    if (j->list) KEEP(j->list);
    JV out = r < 0 ? EXC : r ? str_u16(rt, j->b.p, (int)j->b.n) : UNDEF;
    wf(rt->m, j->b.p); wf(rt->m, j);
    return out;
}
F(json_text) { UNUSED; return js_json_text(rt, ARG(0), ARG(1), ARG(2)); }

/* ==== global functions ============================================================================================================== */
F(g_encode)                                                   /* 0 encodeURIComponent, 1 encodeURI, 2 escape */
{
    UNUSED;
    SARG(s, ARG(0));
    static const char *const ok[] = { "-_.!~*'()", "-_.!~*'();/?:@&=+$,#", "@*_+-./" };
    Buf b = { rt->m, NULL, 0, 0 };
    for (u32 i = 0; i < s->len; i++) {
        u32 c = s->s[i];
        if ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || (c < 128 && c && strchr(ok[magic], (int)c))) { bch(&b, (int)c); continue; }
        if (magic == 2) { bfmt(&b, c < 256 ? "%%%02X" : "%%u%04X", c); continue; }
        if (c >= 0xDC00 && c < 0xE000) goto bad;
        if (c >= 0xD800 && c < 0xDC00) { if (i + 1 >= s->len || s->s[i + 1] < 0xDC00 || s->s[i + 1] >= 0xE000) goto bad; c = 0x10000 + ((c - 0xD800) << 10) + (s->s[++i] - 0xDC00u); }
        char t[4];
        int n = utf8_put(t, c);
        for (int k = 0; k < n; k++) bfmt(&b, "%%%02X", (u8)t[k]);
    }
    JV r = str_u8(rt, bdone(&b), b.n);
    wf(rt->m, b.p);
    return r;
bad:
    wf(rt->m, b.p);
    return throw_err(rt, PR_URIERROR, "URI malformed");
}
static int hex2(const u16 *s, u32 n, u32 i, int cnt) { int v = 0; if (i + (u32)cnt > n) return -1; for (int k = 0; k < cnt; k++) { int c = s[i + (u32)k], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; if (d < 0) return -1; v = v * 16 + d; } return v; }
F(g_decode)
{
    UNUSED;
    SARG(s, ARG(0));
    B16 b = { NULL, 0, 0, rt };
    for (u32 i = 0; i < s->len; i++) {
        u16 c = s->s[i];
        if (c != '%') { b16(&b, &c, 1); continue; }
        if (magic == 2) { int v = i + 1 < s->len && s->s[i + 1] == 'u' ? hex2(s->s, s->len, i + 2, 4) : -1; if (v >= 0) i += 5; else if ((v = hex2(s->s, s->len, i + 1, 2)) >= 0) i += 2; else v = '%'; c = (u16)v; b16(&b, &c, 1); continue; }
        char t[5];
        int v = hex2(s->s, s->len, i + 1, 2), n = 1, at = 0;
        u32 st = i;
        if (v < 0) goto bad;
        t[0] = (char)v; i += 2;
        n = v < 0x80 ? 1 : v >= 0xC2 && v < 0xE0 ? 2 : v >= 0xE0 && v < 0xF0 ? 3 : v >= 0xF0 && v < 0xF5 ? 4 : 0;
        if (!n) goto bad;
        for (int k = 1; k < n; k++) { v = i + 1 < s->len && s->s[i + 1] == '%' ? hex2(s->s, s->len, i + 2, 2) : -1; if (v < 0 || (v & 0xC0) != 0x80) goto bad; t[k] = (char)v; i += 3; }
        u32 cp = (u32)utf8_next(t, n, &at);
        if (cp == 0xFFFD && !(n == 3 && (u8)t[0] == 0xEF)) goto bad;
        if (magic == 1 && cp < 128 && strchr(";/?:@&=+$,#", (int)cp) && cp) { b16(&b, s->s + st, 3); continue; }
        u16 u[2];
        if (cp >= 0x10000) { u[0] = (u16)(0xD800 + ((cp - 0x10000) >> 10)); u[1] = (u16)(0xDC00 + ((cp - 0x10000) & 1023)); b16(&b, u, 2); } else { u[0] = (u16)cp; b16(&b, u, 1); }
    }
    JV r = str_u16(rt, b.p, (int)b.n);
    wf(rt->m, b.p);
    return r;
bad:
    wf(rt->m, b.p);
    return throw_err(rt, PR_URIERROR, "URI malformed");
}
F(g_eval) { UNUSED; if (!is_str(ARG(0))) return ARG(0); JStr *s = flat(rt, STR(argv[0])); return js_run(rt, s->s, (int)s->len, "eval", 1, 1); }      /* always in the global scope */

/* ==== putting it together ================================================================================================================ */
JObj *js_ctor(RT *rt, const char *name, NativeFn f, int argc, int magic, JObj *proto)
{
    JObj *c = new_fn(rt, name, f, argc, magic);
    c->h.b |= OF_CTOR;
    if (proto) { add_prop(rt, c, rt->atom[A_prototype], mk_obj(proto), 0); def(rt, proto, "constructor", mk_obj(c), PF_W | PF_C); }
    if (rt->global) def(rt, rt->global, name, mk_obj(c), PF_W | PF_C);
    return c;
}
typedef struct { const char *n; NativeFn f; u8 argc, magic; } FnDef;
static void fns(RT *rt, JObj *o, const FnDef *d, int n) { for (int i = 0; i < n; i++) def_fn(rt, o, d[i].n, d[i].f, d[i].argc, d[i].magic); }
#define FNS(o, ...) do { static const FnDef t_[] = { __VA_ARGS__ }; fns(rt, o, t_, COUNT(t_)); } while (0)
void lib_init(RT *rt)
{
    JObj **P_ = rt->proto;
    P_[PR_OBJECT] = new_obj(rt, O_OBJECT, NULL);
    P_[PR_FUNCTION] = new_obj(rt, O_OBJECT, P_[PR_OBJECT]);
    P_[PR_ARRAY] = new_obj(rt, O_ARRAY, P_[PR_OBJECT]);
    P_[PR_STRING] = new_obj(rt, O_STRING, P_[PR_OBJECT]); P_[PR_STRING]->v = rt->atom[A_empty];
    P_[PR_NUMBER] = new_obj(rt, O_NUM, P_[PR_OBJECT]); P_[PR_NUMBER]->v = mk_num(0);
    P_[PR_BOOLEAN] = new_obj(rt, O_BOOL, P_[PR_OBJECT]); P_[PR_BOOLEAN]->v = JFALSE;
    for (int i = PR_SYMBOL; i < PR_COUNT; i++) P_[i] = new_obj(rt, O_OBJECT, P_[i >= PR_TYPEERROR && i <= PR_AGGREGATEERROR ? PR_ERROR : i >= PR_TYPED0 ? PR_TYPED : i == PR_ARRITER || i == PR_GEN ? PR_ITER : PR_OBJECT]);
    JObj *g = rt->global = new_obj(rt, O_WINDOW, P_[PR_OBJECT]);
    rt->lex = new_obj(rt, O_OBJECT, NULL);
    def(rt, g, "globalThis", mk_obj(g), PF_W | PF_C); def(rt, g, "undefined", UNDEF, 0); def(rt, g, "NaN", mk_num(NAN), 0); def(rt, g, "Infinity", mk_num(INFINITY), 0);

    JObj *c = js_ctor(rt, "Object", obj_ctor, 1, 0, P_[PR_OBJECT]);
    FNS(c, { "keys", obj_keys, 1, 0 }, { "values", obj_keys, 1, 1 }, { "entries", obj_keys, 1, 2 }, { "assign", obj_assign, 2, 0 }, { "defineProperty", obj_define, 3, 0 }, { "defineProperties", obj_defines, 2, 0 }, { "create", obj_create, 2, 0 },
        { "getOwnPropertyDescriptor", obj_getdesc, 2, 0 }, { "getOwnPropertyDescriptors", obj_getdesc, 1, 1 }, { "getOwnPropertyNames", obj_names, 1, 1 }, { "getOwnPropertySymbols", obj_names, 1, 2 }, { "getPrototypeOf", obj_getproto, 1, 0 }, { "setPrototypeOf", obj_setproto, 2, 0 },
        { "freeze", obj_freeze, 1, 0 }, { "seal", obj_freeze, 1, 1 }, { "preventExtensions", obj_freeze, 1, 2 }, { "isFrozen", obj_isfrozen, 1, 0 }, { "isSealed", obj_isfrozen, 1, 1 }, { "isExtensible", obj_isfrozen, 1, 2 }, { "is", obj_is, 2, 0 }, { "fromEntries", obj_fromentries, 1, 0 }, { "hasOwn", obj_hasown, 2, 1 }, { "groupBy", obj_groupby, 2, 0 });
    FNS(P_[PR_OBJECT], { "hasOwnProperty", obj_hasown, 1, 0 }, { "propertyIsEnumerable", obj_propenum, 1, 0 }, { "isPrototypeOf", obj_isproto, 1, 0 }, { "toString", obj_tostring, 0, 0 }, { "toLocaleString", obj_tolocale, 0, 0 }, { "valueOf", obj_valueof, 0, 0 }, { "__defineGetter__", obj_defget, 2, 0 }, { "__defineSetter__", obj_defget, 2, 1 });
    def(rt, P_[PR_OBJECT], "__proto__", mk_obj(new_pair(rt, mk_obj(new_fn(rt, "__proto__", obj_getproto, 0, 1)), mk_obj(new_fn(rt, "__proto__", obj_setproto, 1, 1)))), PF_C | PF_ACC);

    c = js_ctor(rt, "Function", fn_ctor, 1, 0, P_[PR_FUNCTION]);
    FNS(P_[PR_FUNCTION], { "call", fn_call, 1, 0 }, { "apply", fn_apply, 2, 0 }, { "bind", fn_bind, 1, 0 }, { "toString", fn_tostring, 0, 0 });
    def_sym(rt, P_[PR_FUNCTION], Y_hasInstance, mk_obj(new_fn(rt, "[Symbol.hasInstance]", fn_hasinst, 1, 0)), 0);

    c = js_ctor(rt, "Array", arr_ctor, 1, 0, P_[PR_ARRAY]);
    FNS(c, { "isArray", arr_isarray, 1, 0 }, { "of", arr_of, 0, 0 }, { "from", arr_from, 1, 0 });
    JObj *a = P_[PR_ARRAY];
    FNS(a, { "push", arr_push_, 1, 0 }, { "pop", arr_pop, 0, 0 }, { "shift", arr_splice, 0, 1 }, { "unshift", arr_splice, 1, 2 }, { "splice", arr_splice, 2, 0 }, { "toSpliced", arr_splice, 2, 3 }, { "slice", arr_slice, 2, 0 }, { "concat", arr_concat, 1, 0 }, { "join", arr_join, 1, 0 }, { "toString", arr_join, 0, 1 }, { "toLocaleString", arr_join, 0, 1 },
        { "reverse", arr_reverse, 0, 0 }, { "toReversed", arr_reverse, 0, 1 }, { "indexOf", arr_indexof, 1, 0 }, { "lastIndexOf", arr_indexof, 1, 1 }, { "includes", arr_indexof, 1, 2 }, { "forEach", arr_each, 1, 0 }, { "map", arr_each, 1, 1 }, { "filter", arr_each, 1, 2 }, { "some", arr_each, 1, 3 }, { "every", arr_each, 1, 4 }, { "find", arr_each, 1, 5 }, { "findIndex", arr_each, 1, 6 }, { "findLast", arr_each, 1, 7 }, { "findLastIndex", arr_each, 1, 8 },
        { "reduce", arr_reduce, 1, 0 }, { "reduceRight", arr_reduce, 1, 1 }, { "sort", arr_sort, 1, 0 }, { "toSorted", arr_sort, 1, 1 }, { "flat", arr_flat, 0, 0 }, { "flatMap", arr_flat, 1, 1 }, { "fill", arr_fill, 1, 0 }, { "at", arr_at, 1, 0 }, { "with", arr_with, 2, 0 }, { "copyWithin", arr_copywithin, 2, 0 }, { "values", arr_iter, 0, 0 }, { "keys", arr_iter, 0, 1 }, { "entries", arr_iter, 0, 2 });
    def_sym(rt, a, Y_iterator, get_c(rt, mk_obj(a), "values"), PF_W | PF_C);
    def_sym(rt, P_[PR_ITER], Y_iterator, mk_obj(new_fn(rt, "[Symbol.iterator]", ret_self, 0, 0)), PF_W | PF_C);
    def_fn(rt, P_[PR_ARRITER], "next", arriter_next, 0, 0);
    def_sym(rt, P_[PR_ARRITER], Y_toStringTag, str_c(rt, "Array Iterator"), PF_C);

    c = js_ctor(rt, "String", str_ctor, 1, 0, P_[PR_STRING]);
    FNS(c, { "fromCharCode", str_fromcode, 1, 0 }, { "fromCodePoint", str_fromcode, 1, 1 }, { "raw", str_raw_, 1, 0 });
    a = P_[PR_STRING];
    FNS(a, { "toString", str_tostring, 0, 0 }, { "valueOf", str_tostring, 0, 0 }, { "charAt", str_charat, 1, 0 }, { "charCodeAt", str_charat, 1, 1 }, { "codePointAt", str_charat, 1, 2 }, { "at", str_charat, 1, 3 }, { "indexOf", str_indexof, 1, 0 }, { "lastIndexOf", str_indexof, 1, 1 }, { "includes", str_indexof, 1, 2 }, { "startsWith", str_indexof, 1, 3 }, { "endsWith", str_indexof, 1, 4 },
        { "slice", str_slice, 2, 0 }, { "substring", str_slice, 2, 1 }, { "substr", str_slice, 2, 2 }, { "toLowerCase", str_case, 0, 0 }, { "toUpperCase", str_case, 0, 1 }, { "toLocaleLowerCase", str_case, 0, 0 }, { "toLocaleUpperCase", str_case, 0, 1 }, { "trim", str_trim, 0, 0 }, { "trimStart", str_trim, 0, 1 }, { "trimEnd", str_trim, 0, 2 }, { "trimLeft", str_trim, 0, 1 }, { "trimRight", str_trim, 0, 2 },
        { "padStart", str_pad, 2, 0 }, { "padEnd", str_pad, 2, 1 }, { "repeat", str_repeat, 1, 0 }, { "concat", str_concat, 1, 0 }, { "localeCompare", str_locale, 1, 0 }, { "normalize", str_normalize, 0, 0 }, { "match", str_match, 1, 0 }, { "matchAll", str_match, 1, 1 }, { "search", str_match, 1, 2 }, { "replace", str_replace, 2, 0 }, { "replaceAll", str_replace, 2, 1 }, { "split", str_split, 2, 0 }, { "isWellFormed", str_html, 0, 0 });
    def_sym(rt, a, Y_iterator, mk_obj(new_fn(rt, "[Symbol.iterator]", str_iter, 0, 0)), PF_W | PF_C);

    c = js_ctor(rt, "Number", num_ctor, 1, 0, P_[PR_NUMBER]);
    FNS(c, { "isNaN", num_is, 1, 0 }, { "isFinite", num_is, 1, 1 }, { "isInteger", num_is, 1, 2 }, { "isSafeInteger", num_is, 1, 3 });
    FNS(P_[PR_NUMBER], { "toString", num_tostring, 1, 0 }, { "valueOf", num_valueof, 0, 0 }, { "toFixed", num_fixed, 1, 0 }, { "toPrecision", num_fixed, 1, 1 }, { "toExponential", num_fixed, 1, 2 }, { "toLocaleString", num_locale, 0, 0 });
    static const struct { const char *n; double v; } nc[] = { { "MAX_SAFE_INTEGER", 9007199254740991.0 }, { "MIN_SAFE_INTEGER", -9007199254740991.0 }, { "MAX_VALUE", 1.7976931348623157e308 }, { "MIN_VALUE", 5e-324 }, { "EPSILON", 2.220446049250313e-16 }, { "POSITIVE_INFINITY", INFINITY }, { "NEGATIVE_INFINITY", -INFINITY }, { "NaN", NAN } };
    for (int i = 0; i < COUNT(nc); i++) def(rt, c, nc[i].n, mk_num(nc[i].v), 0);
    FNS(g, { "parseInt", g_parseint, 2, 0 }, { "parseFloat", g_parsefloat, 1, 0 }, { "isNaN", g_isnan, 1, 0 }, { "isFinite", g_isnan, 1, 1 }, { "encodeURIComponent", g_encode, 1, 0 }, { "encodeURI", g_encode, 1, 1 }, { "escape", g_encode, 1, 2 }, { "decodeURIComponent", g_decode, 1, 0 }, { "decodeURI", g_decode, 1, 1 }, { "unescape", g_decode, 1, 2 }, { "eval", g_eval, 1, 0 });
    def(rt, c, "parseInt", get_c(rt, mk_obj(g), "parseInt"), PF_W | PF_C); def(rt, c, "parseFloat", get_c(rt, mk_obj(g), "parseFloat"), PF_W | PF_C);
    js_ctor(rt, "Boolean", bool_ctor, 1, 0, P_[PR_BOOLEAN]);
    FNS(P_[PR_BOOLEAN], { "toString", bool_tostring, 0, 0 }, { "valueOf", bool_tostring, 0, 1 });

    c = js_ctor(rt, "Symbol", sym_ctor, 0, 0, P_[PR_SYMBOL]);
    FNS(c, { "for", sym_for, 1, 0 }, { "keyFor", sym_keyfor, 1, 0 });
    static const char *const sn[] = { "iterator", "asyncIterator", "hasInstance", "toPrimitive", "toStringTag", "species", "isConcatSpreadable", "unscopables", "match", "replace", "split", "search", "matchAll" };
    for (int i = 0; i < Y_COUNT; i++) def(rt, c, sn[i], rt->sym[i], 0);
    FNS(P_[PR_SYMBOL], { "toString", sym_tostring, 0, 0 }, { "valueOf", sym_tostring, 0, 1 });
    def_acc(rt, P_[PR_SYMBOL], "description", sym_tostring, NULL, 2);
    def_sym(rt, P_[PR_SYMBOL], Y_toStringTag, str_c(rt, "Symbol"), PF_C);

    JObj *m = new_plain(rt);
    def(rt, g, "Math", mk_obj(m), PF_W | PF_C);
    def_sym(rt, m, Y_toStringTag, str_c(rt, "Math"), PF_C);
    static const char *const m1[] = { "abs", "floor", "ceil", "round", "trunc", "sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "exp", "log", "log2", "log10", "cbrt", "sign", "fround", "sinh", "cosh", "tanh", "expm1", "log1p", "asinh", "acosh", "atanh", "clz32" };
    for (int i = 0; i < COUNT(m1); i++) def_fn(rt, m, m1[i], math1, 1, i);
    FNS(m, { "pow", math_pow, 2, 0 }, { "atan2", math_pow, 2, 1 }, { "imul", math_pow, 2, 2 }, { "min", math_max, 2, 0 }, { "max", math_max, 2, 1 }, { "hypot", math_hypot, 2, 0 }, { "random", math_random, 0, 0 });
    static const struct { const char *n; double v; } mc[] = { { "PI", 3.141592653589793 }, { "E", 2.718281828459045 }, { "LN2", .6931471805599453 }, { "LN10", 2.302585092994046 }, { "LOG2E", 1.4426950408889634 }, { "LOG10E", .4342944819032518 }, { "SQRT2", 1.4142135623730951 }, { "SQRT1_2", .7071067811865476 } };
    for (int i = 0; i < COUNT(mc); i++) def(rt, m, mc[i].n, mk_num(mc[i].v), 0);

    c = js_ctor(rt, "Date", date_ctor, 7, 0, P_[PR_DATE]);
    FNS(c, { "now", date_static, 0, 0 }, { "parse", date_static, 1, 1 }, { "UTC", date_static, 7, 2 });
    static const char *const dg[] = { "FullYear", "Month", "Date", "Hours", "Minutes", "Seconds", "Milliseconds", "Day" };
    static char dn[8][4][24];
    for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) { snprintf(dn[i][k], 24, "%s%s%s", k & 1 ? "set" : "get", k & 2 ? "UTC" : "", dg[i]); if (i == 7 && k & 1) continue; def_fn(rt, P_[PR_DATE], dn[i][k], k & 1 ? date_set : date_get, k & 1, i | (k & 2 ? 16 : 0)); }
    FNS(P_[PR_DATE], { "getTime", date_get, 0, 8 }, { "valueOf", date_get, 0, 8 }, { "getTimezoneOffset", date_get, 0, 9 }, { "getYear", date_get, 0, 10 }, { "setTime", date_set, 1, 8 }, { "toString", date_tostring, 0, 0 }, { "toDateString", date_tostring, 0, 1 }, { "toTimeString", date_tostring, 0, 2 }, { "toUTCString", date_tostring, 0, 3 }, { "toGMTString", date_tostring, 0, 3 }, { "toISOString", date_tostring, 0, 4 },
        { "toLocaleString", date_tostring, 0, 5 }, { "toLocaleDateString", date_tostring, 0, 6 }, { "toLocaleTimeString", date_tostring, 0, 7 }, { "toJSON", date_tojson, 1, 0 });
    def_sym(rt, P_[PR_DATE], Y_toPrimitive, mk_obj(new_fn(rt, "[Symbol.toPrimitive]", date_toprim, 1, 0)), PF_C);

    js_ctor(rt, "RegExp", re_ctor, 2, 0, P_[PR_REGEX]);
    FNS(P_[PR_REGEX], { "exec", re_exec_, 1, 0 }, { "test", re_exec_, 1, 1 }, { "toString", re_tostring, 0, 0 });
    static const struct { const char *n; int m; } rf[] = { { "source", 0 }, { "flags", 1 }, { "global", 'g' }, { "ignoreCase", 'i' }, { "multiline", 'm' }, { "dotAll", 's' }, { "unicode", 'u' }, { "sticky", 'y' } };
    for (int i = 0; i < COUNT(rf); i++) def_acc(rt, P_[PR_REGEX], rf[i].n, re_get, NULL, rf[i].m);

    static const char *const en[] = { "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError", "EvalError", "URIError", "AggregateError" };
    JObj *base = NULL;
    for (int i = 0; i < 8; i++) { c = js_ctor(rt, en[i], err_ctor, 1, PR_ERROR + i, P_[PR_ERROR + i]); if (i) c->proto = base; else base = c; def(rt, P_[PR_ERROR + i], "name", str_c(rt, en[i]), PF_W | PF_C); def(rt, P_[PR_ERROR + i], "message", rt->atom[A_empty], PF_W | PF_C); }
    def_fn(rt, P_[PR_ERROR], "toString", err_tostring, 0, 0);
    def_fn(rt, base, "captureStackTrace", err_capture, 1, 0);

    JObj *j = new_plain(rt);
    def(rt, g, "JSON", mk_obj(j), PF_W | PF_C);
    FNS(j, { "parse", json_parse, 2, 0 }, { "stringify", json_text, 3, 0 });
    def_sym(rt, j, Y_toStringTag, str_c(rt, "JSON"), PF_C);
}
