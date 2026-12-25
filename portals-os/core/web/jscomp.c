/*
 * jscomp.c - from the tree to byte code. First every name is matched with its
 * declaration (which variables do inner functions use?), then code is made for
 * a stack machine. A variable no closure uses lives in the frame, the others
 * in environments on the heap; a scope that has some makes its own, a loop
 * with let a fresh one per round.
 */
#include "js.h"

/* ==== names ============================================================================ */
typedef struct { RT *rt; Arena *a; int failed; } An;
static u32 vhash(JV n) { return (u32)(n >> 4) * 2654435761u >> 16; }
static Var *var_in(Scope *s, JV name)
{
    if (!s->tab) { for (Var *v = s->vars; v; v = v->next) if (v->name == name) return v; return NULL; }
    for (u32 h = vhash(name) & (u32)(s->ntab - 1); s->tab[h]; h = (h + 1) & (u32)(s->ntab - 1)) if (s->tab[h]->name == name) return s->tab[h];
    return NULL;
}
static void tab_put(Scope *s, Var *v) { u32 h = vhash(v->name) & (u32)(s->ntab - 1); while (s->tab[h]) h = (h + 1) & (u32)(s->ntab - 1); s->tab[h] = v; }
static Var *declare(An *c, Scope *s, JV name, int kind)
{
    Var *v = var_in(s, name);
    if (v) {
        int lex = kind == VK_LET || kind == VK_CONST || kind == VK_CLASS, was = v->kind == VK_LET || v->kind == VK_CONST || v->kind == VK_CLASS;
        if (!v->implicit && (lex || was) && !(v->kind == VK_CATCH)) { if (!c->failed) { char *n = to_u8(c->rt, name, NULL); throw_err(c->rt, PR_SYNTAXERROR, "Identifier '%s' has already been declared", n); wf(c->rt->m, n); } c->failed = 1; }
        if (kind != VK_VAR || v->implicit) v->kind = (u8)kind;
        v->implicit = 0;
        return v;
    }
    v = aa(c->a, sizeof *v);
    v->name = name; v->kind = (u8)kind; v->sc = s; v->slot = -1;
    if (s->last) s->last->next = v; else s->vars = v;
    s->last = v;
    s->nvars++;
    if (s->nvars > 8) {
        if (!s->tab || s->nvars * 2 > s->ntab) { s->ntab = s->ntab ? s->ntab * 2 : 32; s->tab = aa(c->a, (size_t)s->ntab * sizeof(Var *)); for (Var *q = s->vars; q; q = q->next) tab_put(s, q); }
        else tab_put(s, v);
    }
    return v;
}
static Scope *scope(An *c, Scope *up, JN *fn, int is_fn) { Scope *s = aa(c->a, sizeof *s); s->up = up; s->fn = fn; s->is_fn = is_fn; return s; }
static void names_of(An *c, Scope *s, JN *p, int kind)      /* every name a pattern binds */
{
    if (!p || !stack_ok(c->rt->m)) return;
    switch (p->t) {
    case E_ID: declare(c, s, p->s, kind); break;
    case E_DEF: case E_SPREAD: names_of(c, s, p->a, kind); break;
    case E_ARR: for (JN *e = p->a; e; e = e->next) names_of(c, s, e, kind); break;
    case E_OBJ: for (JN *e = p->a; e; e = e->next) names_of(c, s, e->t == E_SPREAD ? e->a : e->b, kind); break;
    }
}
static void hoist(An *c, Scope *s, JN *n)                   /* var declarations below the statements n */
{
    if (!stack_ok(c->rt->m)) { c->failed = 1; return; }
    for (; n; n = n->next) switch (n->t) {
    case S_VAR: if (n->op == VK_VAR) for (JN *d = n->a; d; d = d->next) names_of(c, s, d->a, VK_VAR); break;
    case S_BLOCK: hoist(c, s, n->a); break;
    case S_IF: hoist(c, s, n->b); hoist(c, s, n->c); break;
    case S_FOR: case S_FORIN: case S_FOROF: if (n->a && n->a->t == S_VAR) hoist(c, s, n->a); hoist(c, s, n->d); break;
    case S_WHILE: case S_DO: hoist(c, s, n->b); break;
    case S_LABEL: hoist(c, s, n->a); break;
    case S_TRY: hoist(c, s, n->a); hoist(c, s, n->b); hoist(c, s, n->c); break;
    case S_SWITCH: for (JN *k = n->b; k; k = k->next) hoist(c, s, k->b); break;
    }
}
static int has_lex(JN *n) { for (; n; n = n->next) { JN *q = n; while (q && q->t == S_LABEL) q = q->a; if (q && ((q->t == S_VAR && q->op != VK_VAR) || q->t == S_CLASS || q->t == S_FUNC)) return 1; } return 0; }
static void lexicals(An *c, Scope *s, JN *n, int top)       /* let, const, class and functions directly in a block */
{
    for (; n; n = n->next) {
        JN *q = n;
        while (q && q->t == S_LABEL) q = q->a;
        if (!q) continue;
        if (q->t == S_VAR && q->op != VK_VAR) for (JN *d = q->a; d; d = d->next) names_of(c, s, d->a, q->op);
        if (q->t == S_CLASS) declare(c, s, q->s, VK_CLASS);
        if (q->t == S_FUNC) declare(c, s, q->s, VK_FUNC);
    }
    (void)top;
}
static void walk(An *c, Scope *s, JN *n);
static void walk_list(An *c, Scope *s, JN *n) { for (; n; n = n->next) walk(c, s, n); }
static Var *lookup(Scope *s, JV name, JN *fn)
{
    for (; s; s = s->up) { if (s->global) return NULL; Var *v = var_in(s, name); if (v) { if (s->fn != fn) v->captured = 1; return v; } }
    return NULL;
}
static void walk_fn(An *c, Scope *up, JN *f)
{
    if (!stack_ok(c->rt->m)) { c->failed = 1; return; }
    Scope *s = scope(c, up, f, 1);
    f->sc = s;
    if (!is_undef(f->s) && (f->fl & FN_EXPR) && !(f->fl & (FN_ARROW | FN_METHOD))) { Var *v = declare(c, s, f->s, VK_FUNC); v->implicit = 1; }
    for (JN *p = f->a; p; p = p->next) names_of(c, s, p, VK_PARAM);
    hoist(c, s, f->b);
    lexicals(c, s, f->b, 1);
    walk_list(c, s, f->a);
    walk_list(c, s, f->b);
}
static void walk(An *c, Scope *s, JN *n)
{
    if (!n || c->failed) return;
    if (!stack_ok(c->rt->m)) { c->failed = 1; return; }
    switch (n->t) {
    case E_ID: {
        Var *v = lookup(s, n->s, s->fn);
        if (!v && n->s == c->rt->atom[A_arguments]) {       /* the nearest function that is no arrow has one */
            Scope *q = s;
            while (q && !q->global && !(q->is_fn && !(q->fn->fl & FN_ARROW))) q = q->up;
            if (q && !q->global) { v = declare(c, q, n->s, VK_VAR); q->fn->fl |= FN_ARGS; if (q->fn != s->fn) v->captured = 1; }
        }
        n->sc = (Scope *)(void *)v;
        return;
    }
    case E_FUNC: walk_fn(c, s, n); return;
    case S_FUNC: { Var *v = lookup(s, n->s, s->fn); n->sc = (Scope *)(void *)v; walk_fn(c, s, n->a); return; }
    case E_CLASS: case S_CLASS: {
        walk(c, s, n->a);
        if (n->t == S_CLASS) n->sc2 = (Scope *)(void *)lookup(s, n->s, s->fn);
        Scope *k = s;
        if (!is_undef(n->s)) { k = scope(c, s, s->fn, 0); declare(c, k, n->s, VK_CONST); n->sc = k; }
        if (!n->b) {                                       /* the constructor nobody wrote */
            JN *f = aa(c->a, sizeof *f);
            f->t = E_FUNC; f->line = n->line; f->s = UNDEF; f->fl = (u16)(FN_METHOD | FN_EXPR | FN_STRICT | FN_CTOR | (n->a ? FN_DERIVED : FN_SIMPLE)); f->p0 = n->p0; f->p1 = n->p1;
            if (n->a) {
                JN *sp = aa(c->a, sizeof *sp), *id = aa(c->a, sizeof *id), *id2 = aa(c->a, sizeof *id2), *sp2 = aa(c->a, sizeof *sp2), *call = aa(c->a, sizeof *call), *ar = aa(c->a, sizeof *ar), *st = aa(c->a, sizeof *st), *su = aa(c->a, sizeof *su);
                id->t = id2->t = E_ID; id->s = id2->s = intern_c(c->rt, "args"); sp->t = sp2->t = E_SPREAD; sp->a = id; sp2->a = id2; f->a = sp;
                ar->t = E_ARGS; ar->a = sp2; ar->fl = 1; ar->n = 1; su->t = E_SUPER; call->t = E_CALL; call->a = su; call->b = ar; st->t = S_EXPR; st->a = call; f->b = st;
            }
            n->b = f;
        }
        walk(c, k, n->b);
        /* the fields become one function that is called with the new object */
        JN *ff = NULL, **at = NULL;
        for (JN *m = n->c, **pm = &n->c; m; m = *pm) {
            if (m->fl & FN_COMPUTED) walk(c, k, m->a);
            if (m->op == 'f' && !(m->fl & FN_STATIC)) {
                *pm = m->next; m->next = NULL;
                if (!ff) { ff = aa(c->a, sizeof *ff); ff->t = E_FUNC; ff->s = UNDEF; ff->line = m->line; ff->fl = FN_METHOD | FN_EXPR | FN_STRICT | FN_SIMPLE; at = &ff->b; }
                if (m->b) m->b = m->b->b->a;               /* the expression itself */
                *at = m; at = &m->next;
                continue;
            }
            if (m->b) walk(c, k, m->b);
            pm = &m->next;
        }
        if (ff) { walk(c, k, ff); n->d = ff; }
        return;
    }
    case E_PROP: if (n->fl & FN_COMPUTED) walk(c, s, n->a); walk(c, s, n->b); return;
    case S_BLOCK:
        if (has_lex(n->a)) { Scope *k = scope(c, s, s->fn, 0); n->sc = k; lexicals(c, k, n->a, 0); s = k; }
        walk_list(c, s, n->a);
        return;
    case S_FOR: case S_FORIN: case S_FOROF:
        if (n->t != S_FOR) walk(c, s, n->b);
        if (n->a && n->a->t == S_VAR && n->a->op != VK_VAR) { Scope *k = scope(c, s, s->fn, 0); n->sc = k; lexicals(c, k, n->a, 0); s = k; }
        walk(c, s, n->a);
        if (n->t == S_FOR) { walk(c, s, n->b); walk(c, s, n->c); }
        walk(c, s, n->d);
        return;
    case S_VAR: for (JN *d = n->a; d; d = d->next) { walk(c, s, d->a); walk(c, s, d->b); } return;
    case S_TRY:
        walk(c, s, n->a);
        if (n->b) { Scope *k = s; if (n->d) { k = scope(c, s, s->fn, 0); names_of(c, k, n->d, VK_CATCH); n->sc2 = k; walk(c, k, n->d); } walk(c, k, n->b); }
        walk(c, s, n->c);
        return;
    case S_SWITCH: {
        walk(c, s, n->a);
        int lex = 0;
        for (JN *k = n->b; k; k = k->next) lex |= has_lex(k->b);
        if (lex) { Scope *k = scope(c, s, s->fn, 0); n->sc = k; for (JN *q = n->b; q; q = q->next) lexicals(c, k, q->b, 0); s = k; }
        for (JN *k = n->b; k; k = k->next) { walk(c, s, k->a); walk_list(c, s, k->b); }
        return;
    }
    case E_TPL: case E_TAGGED: walk(c, s, n->a); walk_list(c, s, n->b); return;
    case E_ARR: case E_OBJ: case E_SEQ: case E_ARGS: walk_list(c, s, n->a); return;
    case E_REGEX: case E_STR: return;
    }
    walk(c, s, n->a); walk(c, s, n->b); walk(c, s, n->c); walk(c, s, n->d);
}

/* ==== code ================================================================================ */
enum { CT_LOOP, CT_SWITCH, CT_LABEL, CT_ENV, CT_FINALLY, CT_FINBODY, CT_ITER, CT_FORIN };
typedef struct Patch { struct Patch *next; int at, sp; } Patch;
typedef struct Ctl { struct Ctl *up; int kind; JV labels[4]; int nl; Patch *brk, *cont, *fin; } Ctl;
typedef struct Cg {
    struct Cg *up; RT *rt; Arena *a; Fn *f; JN *fn; Scope *cs; Ctl *ctl; int ccap, kcap, fcap, hcap, lcap; int sp, last_line, failed, script; Src *src;
    Patch *chain; int in_chain; JV labels[4]; int nl;
} Cg;
static void grow(Cg *c, int more) { while (c->f->n + more > c->ccap) { c->ccap = c->ccap ? c->ccap * 2 : 64; c->f->code = wr(c->rt->m, c->f->code, (size_t)c->ccap * sizeof(int)); } }
static void depth(Cg *c, int d) { c->sp += d; if (c->sp > c->f->maxsp) c->f->maxsp = c->sp; }
static int op(Cg *c, int o, int d) { grow(c, 4); c->f->code[c->f->n++] = o; depth(c, d); return c->f->n; }
static int op1(Cg *c, int o, int x, int d) { op(c, o, d); c->f->code[c->f->n++] = x; return c->f->n - 1; }
static int op2(Cg *c, int o, int x, int y, int d) { op1(c, o, x, d); c->f->code[c->f->n++] = y; return c->f->n - 1; }
static int op3(Cg *c, int o, int x, int y, int z, int d) { op2(c, o, x, y, d); c->f->code[c->f->n++] = z; return c->f->n - 1; }
static void label(Cg *c, int at) { c->f->code[at] = c->f->n; }
static int konst(Cg *c, JV v)
{
    Fn *f = c->f;
    for (int i = f->nk - 1, k = 0; i >= 0 && k < 64; i--, k++) if (f->k[i] == v) return i;
    GROW(c->rt->m, f->k, f->nk, c->kcap);
    f->k[f->nk] = v;
    return f->nk++;
}
static void line_(Cg *c, int l) { if (l && l != c->last_line) { Fn *f = c->f; GROW(c->rt->m, f->lines, f->nlines + 1, c->lcap); f->lines[f->nlines++] = f->n; f->lines[f->nlines++] = l; c->last_line = l; } }
static void bad(Cg *c, const char *m, int line) { if (!c->failed) { c->failed = 1; throw_err(c->rt, PR_SYNTAXERROR, "%s (line %d)", m, line); } }
static int temp(Cg *c) { return c->f->nloc++; }
static void handler(Cg *c, int from, int to, int at, int sp) { if (from >= to) return; Fn *f = c->f; GROW(c->rt->m, f->h, f->nh, c->hcap); f->h[f->nh].from = from; f->h[f->nh].to = to; f->h[f->nh].at = at; f->h[f->nh++].sp = sp; }
static void push_ctl(Cg *c, Ctl *k, int kind) { memset(k, 0, sizeof *k); k->kind = kind; k->up = c->ctl; c->ctl = k; if (kind <= CT_LABEL) { memcpy(k->labels, c->labels, sizeof k->labels); k->nl = c->nl; c->nl = 0; } }
static void pop_ctl(Cg *c) { c->ctl = c->ctl->up; }
static void patch(Cg *c, Patch **l, int at) { Patch *p = aa(c->a, sizeof *p); p->at = at; p->sp = c->sp; p->next = *l; *l = p; }
static void patch_all(Cg *c, Patch *p) { for (; p; p = p->next) label(c, p->at); }

static void ex(Cg *c, JN *n);
static void st(Cg *c, JN *n);
static void st_list(Cg *c, JN *n);
static void func(Cg *c, JN *n, JV name);
static void class_(Cg *c, JN *n, JV name);

/* ---- variables ---- */
static int env_depth(Cg *c, Scope *to) { int d = 0; for (Scope *s = c->cs; s && s != to; s = s->up) d += s->nenv > 0; return d; }
static int is_lex(const Var *v) { return v->kind == VK_LET || v->kind == VK_CONST || v->kind == VK_CLASS; }
static void get_var(Cg *c, Var *v, JV name)
{
    if (!v) { op1(c, OP_GETGLOBAL, konst(c, name), 1); return; }
    int chk = is_lex(v) && !v->ready;
    if (v->captured) { if (chk) op3(c, OP_GETENVC, env_depth(c, v->sc), v->slot, konst(c, name), 1); else op2(c, OP_GETENV, env_depth(c, v->sc), v->slot, 1); }
    else if (chk) op2(c, OP_GETLOCC, v->slot, konst(c, name), 1); else op1(c, OP_GETLOC, v->slot, 1);
}
static void set_var(Cg *c, Var *v, JV name)                /* the value stays on the stack */
{
    if (!v) { op1(c, OP_SETGLOBAL, konst(c, name), 0); return; }
    if (v->kind == VK_CONST) { op1(c, OP_THROWCONST, konst(c, name), 0); return; }
    if (v->implicit) return;                               /* the name of a function expression cannot be changed */
    int chk = is_lex(v) && !v->ready;
    if (v->captured) { if (chk) op3(c, OP_SETENVC, env_depth(c, v->sc), v->slot, konst(c, name), 0); else op2(c, OP_SETENV, env_depth(c, v->sc), v->slot, 0); }
    else if (chk) op2(c, OP_SETLOCC, v->slot, konst(c, name), 0); else op1(c, OP_SETLOC, v->slot, 0);
}
static void init_var(Cg *c, Var *v, JV name, int kind)     /* pops the value */
{
    if (!v) { if (kind == VK_VAR || kind == VK_FUNC) { op1(c, OP_SETGLOBAL, konst(c, name), 0); op(c, OP_POP, -1); } else op1(c, OP_INITLEX, konst(c, name), -1); return; }
    if (v->captured) op2(c, OP_INITENV, env_depth(c, v->sc), v->slot, -1); else op1(c, OP_INITLOC, v->slot, -1);
    v->ready = 1;
}
static void enter(Cg *c, Scope *s, int make)               /* places for the scope's variables; make: PUSHENV as well */
{
    for (Var *v = s->vars; v; v = v->next) { if (v->captured) v->slot = s->nenv++; else if (v->slot < 0) v->slot = c->f->nloc++; }
    c->cs = s;
    if (s->nenv && make) op1(c, OP_PUSHENV, s->nenv, 0);
    for (Var *v = s->vars; v; v = v->next) if (is_lex(v) && !v->captured) { op(c, OP_EMPTY, 1); op1(c, OP_INITLOC, v->slot, -1); }     /* (environments begin that way) */
        else if (v->captured && !is_lex(v) && v->kind != VK_FUNC) { op(c, OP_UNDEF, 1); op2(c, OP_INITENV, 0, v->slot, -1); }
}
static void leave(Cg *c, Scope *s) { if (s->nenv) op(c, OP_POPENV, 0); c->cs = s->up; }
static void hoisted(Cg *c, JN *n)                          /* the functions of a block are there from its beginning */
{
    for (; n; n = n->next) { JN *q = n; while (q && q->t == S_LABEL) q = q->a; if (q && q->t == S_FUNC) { func(c, q->a, q->s); init_var(c, (Var *)(void *)q->sc, q->s, VK_FUNC); } }
}

/* ---- patterns ---- */
static int anon_fn(JN *n) { return (n->t == E_FUNC || n->t == E_CLASS) && is_undef(n->s); }
static void ex_named(Cg *c, JN *n, JV name) { if (anon_fn(n)) { if (n->t == E_FUNC) func(c, n, name); else class_(c, n, name); } else ex(c, n); }
static JV target_name(JN *t) { return t->t == E_ID ? t->s : UNDEF; }
static void assign_to(Cg *c, JN *t, int kind)              /* takes the value from the stack; kind: a VK_ or -1 for an assignment */
{
    if (!stack_ok(c->rt->m)) { bad(c, "The script is nested too deeply", t->line); return; }
    switch (t->t) {
    case E_ID: if (kind < 0) { set_var(c, (Var *)(void *)t->sc, t->s); op(c, OP_POP, -1); } else init_var(c, (Var *)(void *)t->sc, t->s, kind); return;
    case E_MEM: if (t->a->t == E_SUPER) { op(c, OP_THIS, 1); op(c, OP_SWAP, 0); op1(c, OP_SETSUPER, konst(c, t->s), -1); op(c, OP_POP, -1); return; } ex(c, t->a); op(c, OP_SWAP, 0); op1(c, OP_SETPROP, konst(c, t->s), -1); op(c, OP_POP, -1); return;
    case E_IDX: ex(c, t->a); ex(c, t->b); op(c, OP_ROT3, 0); op(c, OP_ROT3, 0); op(c, OP_SETELEM, -2); op(c, OP_POP, -1); return;
    case E_DEF: { int j = op1(c, OP_JNUNDEF, 0, 0); depth(c, -1); ex_named(c, t->b, target_name(t->a)); label(c, j); assign_to(c, t->a, kind); return; }
    case E_ARR:
        op1(c, OP_ITER, 0, 1);
        for (JN *e = t->a; e; e = e->next) {
            if (e->t == E_HOLE) { op(c, OP_ITERVAL, 1); op(c, OP_POP, -1); continue; }
            if (e->t == E_SPREAD) { op(c, OP_ITERREST, 1); assign_to(c, e->a, kind); break; }
            op(c, OP_ITERVAL, 1);
            assign_to(c, e, kind);
        }
        op(c, OP_ITERCLOSE, -2);
        return;
    case E_OBJ: {
        op(c, OP_REQOBJ, 0);
        for (JN *e = t->a; e; e = e->next) {
            if (e->t == E_SPREAD) {
                JObj *names = new_array(c->rt, 0);
                for (JN *q = t->a; q != e; q = q->next) if (!(q->fl & FN_COMPUTED)) arr_push(c->rt, names, q->s);
                op1(c, OP_OBJREST, konst(c, mk_obj(names)), 1);
                assign_to(c, e->a, kind);
                break;
            }
            op(c, OP_DUP, 1);
            if (e->fl & FN_COMPUTED) { ex(c, e->a); op(c, OP_GETELEM, -1); } else op1(c, OP_GETPROP, konst(c, e->s), 0);
            assign_to(c, e->b, kind);
        }
        op(c, OP_POP, -1);
        return;
    }
    }
    bad(c, "Bad assignment target", t->line);
}

/* ---- expressions ---- */
static int args(Cg *c, JN *l)                              /* 0: pushed one by one; 1: as an array */
{
    if (!l) return 0;
    if (!l->fl) { for (JN *e = l->a; e; e = e->next) ex(c, e); return 0; }
    op(c, OP_NEWARR, 1);
    for (JN *e = l->a; e; e = e->next) { if (e->t == E_SPREAD) { ex(c, e->a); op(c, OP_SPREAD, -1); } else { ex(c, e); op(c, OP_APPEND, -1); } }
    return 1;
}
static void opt_jump(Cg *c, JN *n) { if (n->fl & FN_OPT) { int j = op1(c, OP_JNULLISH, 0, 0); depth(c, -1); patch(c, &c->chain, j); depth(c, 1); } }
/* what stands before the brackets of a call: leaves [this, function] */
static void callee(Cg *c, JN *f)
{
    while (f->t == E_SEQ && f->a && !f->a->next) f = f->a;
    if (f->t == E_MEM && f->a->t == E_SUPER) { op(c, OP_THIS, 1); op1(c, OP_GETSUPER, konst(c, f->s), 1); return; }
    if (f->t == E_IDX && f->a->t == E_SUPER) { op(c, OP_THIS, 1); ex(c, f->b); op(c, OP_GETSUPERELEM, 0); return; }
    if (f->t == E_MEM) { ex(c, f->a); opt_jump(c, f); op1(c, OP_GETPROP2, konst(c, f->s), 1); return; }
    if (f->t == E_IDX) { ex(c, f->a); opt_jump(c, f); ex(c, f->b); op(c, OP_GETELEM2, 0); return; }
    op(c, OP_UNDEF, 1);
    ex(c, f);
}
static void chain_end(Cg *c, Patch *mine, int base)        /* after the expression: where the ?. jumps go */
{
    if (!mine) return;
    int end = op1(c, OP_JMP, 0, 0), sp = c->sp;
    Patch *ends = NULL;
    for (Patch *p = mine; p; p = p->next) {
        label(c, p->at);
        c->sp = p->sp;
        while (c->sp > base) op(c, OP_POP, -1);
        op(c, OP_UNDEF, 1);
        patch(c, &ends, op1(c, OP_JMP, 0, 0));
    }
    label(c, end);
    patch_all(c, ends);
    c->sp = sp;
}
static void cond_jump(Cg *c, JN *n, int want, int *at) { ex(c, n); *at = op1(c, want ? OP_JT : OP_JF, 0, -1); }
static void ex(Cg *c, JN *n)
{
    int j, k;
    if (!stack_ok(c->rt->m)) { bad(c, "The script is nested too deeply", n->line); return; }
    if (c->failed) return;
    switch (n->t) {
    case E_NUM: op1(c, OP_CONST, konst(c, mk_num(n->n)), 1); return;
    case E_STR: op1(c, OP_CONST, konst(c, n->s), 1); return;
    case E_NULL: op(c, OP_NUL, 1); return;
    case E_TRUE: op(c, OP_TRU, 1); return;
    case E_FALSE: op(c, OP_FAL, 1); return;
    case E_ID: if (n->s == c->rt->atom[A_undefined] && !n->sc) { op(c, OP_UNDEF, 1); return; } if (!n->sc) line_(c, n->line); get_var(c, (Var *)(void *)n->sc, n->s); return;
    case E_THIS: op(c, OP_THIS, 1); return;
    case E_NEWT: op(c, OP_NEWT, 1); return;
    case E_TPL: {
        int first = 1;
        for (JN *e = n->b; e; e = e->next) {
            if (e->t == E_STR) { if (!first && STR(e->s)->len == 0) continue; op1(c, OP_CONST, konst(c, e->s), 1); } else { ex(c, e); op(c, OP_TOSTR, 0); }
            if (!first) op(c, OP_ADD, -1);
            first = 0;
        }
        return;
    }
    case E_TAGGED: {
        RT *rt = c->rt;
        JObj *a = new_array(rt, 0), *r = new_array(rt, 0);
        int cnt = 0;
        callee(c, n->a);
        for (JN *e = n->b; e; e = e->next) if (e->t == E_STR) { arr_push(rt, a, e->s); arr_push(rt, r, e->a->s); }
        r->h.b |= OF_FROZEN | OF_NOEXT;
        def(rt, a, "raw", mk_obj(r), 0);
        a->h.b |= OF_FROZEN | OF_NOEXT;
        op1(c, OP_CONST, konst(c, mk_obj(a)), 1);
        for (JN *e = n->b; e; e = e->next) if (e->t != E_STR) { ex(c, e); cnt++; }
        line_(c, n->line);
        op1(c, OP_CALL, cnt + 1, -(cnt + 2));
        return;
    }
    case E_REGEX: op2(c, OP_REGEX, konst(c, n->s), konst(c, n->a->s), 1); return;
    case E_ARR:
        op(c, OP_NEWARR, 1);
        for (JN *e = n->a; e; e = e->next) { if (e->t == E_HOLE) op(c, OP_HOLE, 0); else if (e->t == E_SPREAD) { ex(c, e->a); op(c, OP_SPREAD, -1); } else { ex(c, e); op(c, OP_APPEND, -1); } }
        return;
    case E_OBJ:
        op(c, OP_NEWOBJ, 1);
        for (JN *e = n->a; e; e = e->next) {
            if (e->t == E_SPREAD) { ex(c, e->a); op(c, OP_COPYPROPS, -1); continue; }
            int comp = e->fl & FN_COMPUTED;
            if (e->fl & (FN_GET | FN_SET | FN_METHOD)) { if (comp) ex(c, e->a); else op1(c, OP_CONST, konst(c, e->s), 1); func(c, e->b, comp ? UNDEF : e->s); op1(c, e->fl & FN_GET ? OP_DEFGET : e->fl & FN_SET ? OP_DEFSET : OP_DEFMETHOD, 1, -2); continue; }
            if (comp) { ex(c, e->a); ex(c, e->b); op(c, OP_DEFELEM, -2); continue; }
            if (e->s == c->rt->atom[A___proto__] && e->op != 's') { ex(c, e->b); op(c, OP_SETPROTO, -1); continue; }
            ex_named(c, e->b, e->s);
            op1(c, OP_DEFPROP, konst(c, e->s), -1);
        }
        return;
    case E_FUNC: func(c, n, UNDEF); return;
    case E_CLASS: class_(c, n, UNDEF); return;
    case E_SEQ: for (JN *e = n->a; e; e = e->next) { ex(c, e); if (e->next) op(c, OP_POP, -1); } return;
    case E_UN:
        if (n->op == 't' && n->a->t == E_ID && !n->a->sc) { op1(c, OP_TYPEOFGLOBAL, konst(c, n->a->s), 1); return; }
        if (n->op == 'd') {
            JN *t = n->a;
            while (t->t == E_SEQ && t->a && !t->a->next) t = t->a;
            if (t->t == E_CHAIN) t = t->a;
            if (t->t == E_MEM) { ex(c, t->a); op1(c, OP_DELPROP, konst(c, t->s), 0); return; }
            if (t->t == E_IDX) { ex(c, t->a); ex(c, t->b); op(c, OP_DELELEM, -1); return; }
            ex(c, t); op(c, OP_POP, -1); op(c, OP_TRU, 1);
            return;
        }
        ex(c, n->a);
        switch (n->op) { case '!': op(c, OP_NOT, 0); break; case '-': op(c, OP_NEG, 0); break; case '+': op(c, OP_PLUS, 0); break; case '~': op(c, OP_BNOT, 0); break; case 't': op(c, OP_TYPEOF, 0); break; case 'v': op(c, OP_POP, -1); op(c, OP_UNDEF, 1); break; }
        return;
    case E_UPD: {
        JN *t = n->a;
        int o = n->op == '+' ? OP_INC : OP_DEC;
        line_(c, n->line);
        if (t->t == E_ID) { get_var(c, (Var *)(void *)t->sc, t->s); op(c, OP_TONUM, 0); if (n->fl) op(c, OP_DUP, 1); op(c, o, 0); set_var(c, (Var *)(void *)t->sc, t->s); if (n->fl) op(c, OP_POP, -1); return; }
        if (t->t == E_MEM && t->a->t != E_SUPER) { ex(c, t->a); op(c, OP_DUP, 1); op1(c, OP_GETPROP, konst(c, t->s), 0); op(c, OP_TONUM, 0); if (n->fl) { op(c, OP_DUP, 1); op(c, OP_ROT3, 0); } op(c, o, 0); op1(c, OP_SETPROP, konst(c, t->s), -1); if (n->fl) op(c, OP_POP, -1); return; }
        if (t->t == E_IDX && t->a->t != E_SUPER) { ex(c, t->a); ex(c, t->b); op(c, OP_DUP2, 2); op(c, OP_GETELEM, -1); op(c, OP_TONUM, 0); if (n->fl) { op(c, OP_DUP, 1); op(c, OP_ROT4, 0); } op(c, o, 0); op(c, OP_SETELEM, -2); if (n->fl) op(c, OP_POP, -1); return; }
        bad(c, "Bad operand of ++ or --", n->line);
        return;
    }
    case E_BIN: ex(c, n->a); ex(c, n->b); if (n->op == OP_IN || n->op == OP_INSTANCEOF) line_(c, n->line); op(c, n->op, -1); return;
    case E_LOG: ex(c, n->a); j = op1(c, n->op == 1 ? OP_JNNK : n->op == 2 ? OP_JTK : OP_JFK, 0, -1); ex(c, n->b); label(c, j); return;
    case E_COND: cond_jump(c, n->a, 0, &j); ex(c, n->b); k = op1(c, OP_JMP, 0, -1); label(c, j); ex(c, n->c); label(c, k); return;
    case E_ASSIGN: {
        JN *t = n->a;
        int o = n->op, lg = o == 253 ? OP_JFK : o == 254 ? OP_JTK : o == 255 ? OP_JNNK : 0;
        if (o == '=' && !n->fl) {
            if (t->t == E_ID) { ex_named(c, n->b, t->s); line_(c, n->line); set_var(c, (Var *)(void *)t->sc, t->s); return; }
            if (t->t == E_MEM && t->a->t != E_SUPER) { ex(c, t->a); ex_named(c, n->b, t->s); line_(c, t->line); op1(c, OP_SETPROP, konst(c, t->s), -1); return; }
            if (t->t == E_IDX && t->a->t != E_SUPER) { ex(c, t->a); ex(c, t->b); ex(c, n->b); line_(c, t->line); op(c, OP_SETELEM, -2); return; }
            ex(c, n->b);
            op(c, OP_DUP, 1);
            assign_to(c, t, -1);
            return;
        }
        line_(c, n->line);
        if (t->t == E_ID) { get_var(c, (Var *)(void *)t->sc, t->s); if (lg) { j = op1(c, lg, 0, -1); ex_named(c, n->b, t->s); set_var(c, (Var *)(void *)t->sc, t->s); label(c, j); } else { ex(c, n->b); op(c, o, -1); set_var(c, (Var *)(void *)t->sc, t->s); } return; }
        if (t->a->t == E_SUPER) { bad(c, "super cannot be assigned to like this", n->line); return; }
        ex(c, t->a);
        if (t->t == E_IDX) { ex(c, t->b); op(c, OP_DUP2, 2); op(c, OP_GETELEM, -1); } else { op(c, OP_DUP, 1); op1(c, OP_GETPROP, konst(c, t->s), 0); }
        if (!lg) { ex(c, n->b); op(c, o, -1); if (t->t == E_IDX) op(c, OP_SETELEM, -2); else op1(c, OP_SETPROP, konst(c, t->s), -1); return; }
        j = op1(c, lg, 0, -1);
        ex(c, n->b);
        if (t->t == E_IDX) op(c, OP_SETELEM, -2); else op1(c, OP_SETPROP, konst(c, t->s), -1);
        k = op1(c, OP_JMP, 0, 0);
        label(c, j);
        depth(c, t->t == E_IDX ? 2 : 1);
        op(c, OP_SWAP, 0); op(c, OP_POP, -1);
        if (t->t == E_IDX) { op(c, OP_SWAP, 0); op(c, OP_POP, -1); }
        label(c, k);
        return;
    }
    case E_CHAIN: { Patch *was = c->chain; int base = c->sp; c->chain = NULL; ex(c, n->a); Patch *mine = c->chain; c->chain = was; chain_end(c, mine, base); return; }
    case E_MEM:
        if (n->a->t == E_SUPER) { op(c, OP_THIS, 1); op1(c, OP_GETSUPER, konst(c, n->s), 1); op(c, OP_SWAP, 0); op(c, OP_POP, -1); return; }
        ex(c, n->a); opt_jump(c, n); line_(c, n->line); op1(c, OP_GETPROP, konst(c, n->s), 0); return;
    case E_IDX:
        if (n->a->t == E_SUPER) { op(c, OP_THIS, 1); ex(c, n->b); op(c, OP_GETSUPERELEM, 0); op(c, OP_SWAP, 0); op(c, OP_POP, -1); return; }
        ex(c, n->a); opt_jump(c, n); ex(c, n->b); line_(c, n->line); op(c, OP_GETELEM, -1); return;
    case E_CALL: {
        if (n->a->t == E_SUPER) { op(c, OP_NEWARR, 1); for (JN *e = n->b->a; e; e = e->next) { if (e->t == E_SPREAD) { ex(c, e->a); op(c, OP_SPREAD, -1); } else { ex(c, e); op(c, OP_APPEND, -1); } } line_(c, n->line); op(c, OP_SUPERCALL, 0); return; }
        callee(c, n->a);
        opt_jump(c, n);
        int cnt = (int)n->b->n;
        if (args(c, n->b)) { line_(c, n->line); op(c, OP_CALLV, -2); } else { line_(c, n->line); op1(c, OP_CALL, cnt, -(cnt + 1)); }
        return;
    }
    case E_NEW: {
        ex(c, n->a);
        int cnt = n->b ? (int)n->b->n : 0;
        if (args(c, n->b)) { line_(c, n->line); op(c, OP_NEWV, -1); } else { line_(c, n->line); op1(c, OP_NEW, cnt, -cnt); }
        return;
    }
    case E_YIELD:
        if (n->a) ex(c, n->a); else op(c, OP_UNDEF, 1);
        if (n->op == '*' && c->f->flags & FN_ASYNC) {          /* like for await (x of e) yield x */
            op1(c, OP_ITER, 1, 1);
            int top = c->f->n, sp = c->sp;
            op(c, OP_ITERCALL, 1); op(c, OP_AWAIT, 0);
            int j = op1(c, OP_ITERUNWRAP, 0, 0);
            op(c, OP_YIELD, 0); op(c, OP_POP, -1); op1(c, OP_JMP, top, 0);
            label(c, j); c->sp = sp; op(c, OP_POP, -1); op(c, OP_POP, -1); op(c, OP_UNDEF, 1);
        } else if (n->op == '*') { op1(c, OP_ITER, 0, 1); op(c, OP_UNDEF, 1); op(c, OP_YIELDSTAR, -2); } else op(c, OP_YIELD, 0);
        return;
    case E_AWAIT: ex(c, n->a); op(c, OP_AWAIT, 0); return;
    case E_SUPER: case E_SPREAD: break;
    }
    bad(c, "Unexpected expression", n->line);
}

/* ---- functions and classes ---- */
static Fn *gen_fn(Cg *up, RT *rt, Arena *a, JN *n, JV name, Src *src, int script)
{
    Cg g, *c = &g;
    memset(c, 0, sizeof *c);
    c->up = up; c->rt = rt; c->a = a; c->fn = n; c->src = src; c->script = script;
    Fn *f = c->f = wa(rt->m, sizeof *f);
    f->all = rt->fns; rt->fns = f;                         /* from here on the runtime owns it */
    f->flags = n->fl; f->line = n->line; f->name = !is_undef(n->s) ? n->s : name; f->p0 = n->p0; f->p1 = n->p1; f->src = src; f->arg_slot = f->self_slot = -1;
    c->cs = up ? up->cs : NULL;
    int np = 0;
    for (JN *p = n->a; p; p = p->next) np++;
    f->nloc = f->nargs = np;                               /* the arguments lie in the first places */
    for (JN *p = n->a; p && !(p->t == E_SPREAD || p->t == E_DEF); p = p->next) f->nparam++;
    if (n->sc) {
        int i = 0;
        if (n->fl & FN_SIMPLE) for (JN *p = n->a; p; p = p->next, i++) { Var *v = (Var *)(void *)p->sc; if (v && !v->captured) v->slot = i; }
        enter(c, n->sc, 0);
        f->env0 = n->sc->nenv;
        if (n->fl & FN_ARGS) { Var *v = var_in(n->sc, rt->atom[A_arguments]); f->arg_slot = temp(c); op1(c, OP_GETLOC, f->arg_slot, 1); init_var(c, v, v->name, VK_VAR); }
        Var *self = is_undef(n->s) ? NULL : var_in(n->sc, n->s);
        if (self && self->implicit) { f->self_slot = temp(c); op1(c, OP_GETLOC, f->self_slot, 1); init_var(c, self, n->s, VK_FUNC); }
        i = 0;
        for (JN *p = n->a; p; p = p->next, i++) {
            if (n->fl & FN_SIMPLE) { Var *v = (Var *)(void *)p->sc; if (v && v->captured) { op1(c, OP_GETLOC, i, 1); init_var(c, v, p->s, VK_PARAM); } continue; }
            if (p->t == E_SPREAD) { op1(c, OP_ARGREST, i, 1); assign_to(c, p->a, VK_PARAM); } else { op1(c, OP_GETLOC, i, 1); assign_to(c, p, VK_PARAM); }
        }
    } else if (script) {                                   /* the top level: names go to the global object */
        Scope *s = n->sc2;
        for (Var *v = s->vars; v; v = v->next) op1(c, is_lex(v) ? OP_DEFLEX : OP_DEFVAR, konst(c, v->name), 0);
    }
    hoisted(c, n->b);
    st_list(c, n->b);
    if (script) { op(c, OP_UNDEF, 1); op1(c, OP_RET, 1, -1); } else { op(c, OP_UNDEF, 1); op1(c, OP_RET, 0, -1); }
    if (c->failed && up) up->failed = 1;
    if (c->failed) f->n = 0;
    f->maxsp += 4;
    return f;
}
static void func(Cg *c, JN *n, JV name)
{
    if (!stack_ok(c->rt->m)) { bad(c, "The script is nested too deeply", n->line); return; }
    Fn *f = gen_fn(c, c->rt, c->a, n, name, c->src, 0);
    GROW(c->rt->m, c->f->fns, c->f->nfns, c->fcap);
    c->f->fns[c->f->nfns] = f;
    op1(c, OP_CLOSURE, c->f->nfns++, 1);
}
static void class_(Cg *c, JN *n, JV name)
{
    if (n->a) ex(c, n->a); else op(c, OP_EMPTY, 1);
    if (n->sc) enter(c, n->sc, 1);
    n->b->fl |= FN_CLASS;
    int p0 = n->b->p0, p1 = n->b->p1;
    n->b->p0 = n->p0; n->b->p1 = n->p1;
    func(c, n->b, is_undef(n->s) ? name : n->s);
    n->b->p0 = p0; n->b->p1 = p1;
    op(c, OP_CLASS, 0);                                    /* [super, constructor] -> [constructor, prototype] */
    if (n->d) { func(c, n->d, UNDEF); op(c, OP_FIELDS, -1); }
    if (n->sc) { op(c, OP_SWAP, 0); op(c, OP_DUP, 1); init_var(c, n->sc->vars, n->s, VK_CONST); op(c, OP_SWAP, 0); }
    for (JN *m = n->c; m; m = m->next) {
        int stat = m->fl & FN_STATIC, comp = m->fl & FN_COMPUTED;
        if (stat) op(c, OP_SWAP, 0);
        if (m->op == 'b') { op(c, OP_DUP, 1); func(c, m->b, UNDEF); op1(c, OP_CALL, 0, -1); op(c, OP_POP, -1); }
        else {
            if (comp) ex(c, m->a); else op1(c, OP_CONST, konst(c, m->s), 1);
            if (m->op == 'f') { if (m->b) { op(c, OP_SWAP, 0); op(c, OP_DUP, 1); op(c, OP_ROT3, 0); func(c, m->b, m->s); op1(c, OP_CALL, 0, -1); op(c, OP_DEFELEM, -2); } else { op(c, OP_UNDEF, 1); op(c, OP_DEFELEM, -2); } }
            else { func(c, m->b, comp ? UNDEF : m->s); op1(c, m->fl & FN_GET ? OP_DEFGET : m->fl & FN_SET ? OP_DEFSET : OP_DEFMETHOD, 0, -2); }
        }
        if (stat) op(c, OP_SWAP, 0);
    }
    op(c, OP_POP, -1);
    if (n->sc) leave(c, n->sc);
}

/* ---- statements ---- */
static void unwind(Cg *c, Ctl *to, int cont)               /* leaves everything up to the target; the target itself stays (its own cleanup follows the label) */
{
    int sp = c->sp;
    for (Ctl *k = c->ctl; k && k != to; k = k->up) switch (k->kind) {
    case CT_ENV: op(c, OP_POPENV, 0); break;
    case CT_ITER: op(c, OP_ITERCLOSE, -2); break;
    case CT_FORIN: case CT_FINBODY: op(c, OP_POP, -1); break;
    case CT_FINALLY: patch(c, &k->fin, op1(c, OP_GOSUB, 0, 0)); break;
    }
    (void)cont;
    c->sp = sp;
}
static void block_in(Cg *c, Scope *s, Ctl *k) { if (s) { enter(c, s, 1); if (s->nenv) push_ctl(c, k, CT_ENV); } }
static void block_out(Cg *c, Scope *s) { if (s) { if (s->nenv) pop_ctl(c); leave(c, s); } }
static void loop_body(Cg *c, JN *body) { st(c, body); }
static void st_list(Cg *c, JN *n) { for (; n && !c->failed; n = n->next) st(c, n); }
static void st(Cg *c, JN *n)
{
    int j = -1, top, sp = c->sp;
    Ctl k, e, x;
    if (!stack_ok(c->rt->m)) { bad(c, "The script is nested too deeply", n->line); return; }
    if (c->failed) return;
    line_(c, n->line);
    if (n->t != S_LABEL && n->t != S_FOR && n->t != S_FORIN && n->t != S_FOROF && n->t != S_WHILE && n->t != S_DO && c->nl) c->nl = 0;
    switch (n->t) {
    case S_EMPTY: case S_FUNC: break;
    case S_EXPR: ex(c, n->a); op(c, c->script ? OP_SETRES : OP_POP, -1); break;
    case S_VAR:
        for (JN *d = n->a; d; d = d->next) {
            if (!d->b && n->op == VK_VAR) continue;
            if (!d->b && n->op == VK_CONST) { bad(c, "A const needs a value", n->line); return; }
            if (d->b) ex_named(c, d->b, target_name(d->a)); else op(c, OP_UNDEF, 1);
            assign_to(c, d->a, n->op);
        }
        break;
    case S_CLASS: class_(c, n, n->s); init_var(c, (Var *)(void *)n->sc2, n->s, VK_CLASS); break;
    case S_BLOCK: block_in(c, n->sc, &k); hoisted(c, n->a); st_list(c, n->a); block_out(c, n->sc); break;
    case S_IF: cond_jump(c, n->a, 0, &j); st(c, n->b); if (n->c) { int q = op1(c, OP_JMP, 0, 0); label(c, j); st(c, n->c); label(c, q); } else label(c, j); break;
    case S_WHILE:
        push_ctl(c, &k, CT_LOOP);
        top = c->f->n;
        cond_jump(c, n->a, 0, &j);
        loop_body(c, n->b);
        patch_all(c, k.cont);
        op1(c, OP_JMP, top, 0);
        label(c, j); patch_all(c, k.brk);
        pop_ctl(c);
        break;
    case S_DO:
        push_ctl(c, &k, CT_LOOP);
        top = c->f->n;
        loop_body(c, n->b);
        patch_all(c, k.cont);
        ex(c, n->a); op1(c, OP_JT, top, -1);
        patch_all(c, k.brk);
        pop_ctl(c);
        break;
    case S_FOR: {
        JV lab[4]; int nl = c->nl;
        memcpy(lab, c->labels, sizeof lab);
        block_in(c, n->sc, &e);
        if (n->a) { if (n->a->t == S_VAR) { c->nl = 0; st(c, n->a); } else { ex(c, n->a); op(c, OP_POP, -1); } }
        memcpy(c->labels, lab, sizeof lab); c->nl = nl;
        push_ctl(c, &k, CT_LOOP);
        if (n->sc && n->sc->nenv) op(c, OP_COPYENV, 0);
        top = c->f->n;
        if (n->b) cond_jump(c, n->b, 0, &j);
        loop_body(c, n->d);
        patch_all(c, k.cont);
        if (n->sc && n->sc->nenv) op(c, OP_COPYENV, 0);
        if (n->c) { ex(c, n->c); op(c, OP_POP, -1); }
        op1(c, OP_JMP, top, 0);
        if (n->b) label(c, j);
        patch_all(c, k.brk);
        pop_ctl(c);
        block_out(c, n->sc);
        break;
    }
    case S_FORIN: case S_FOROF: {
        int of = n->t == S_FOROF, aw = n->op;
        JV lab[4]; int nl = c->nl;
        memcpy(lab, c->labels, sizeof lab);
        c->nl = 0;
        ex(c, n->b);
        if (of) op1(c, OP_ITER, aw, 1); else op(c, OP_FORIN, 0);
        /* break leaves the iterator on the stack: it is closed behind the loop */
        push_ctl(c, &x, of ? CT_ITER : CT_FORIN);
        memcpy(c->labels, lab, sizeof lab); c->nl = nl;
        push_ctl(c, &k, CT_LOOP);
        top = c->f->n;
        int hf = c->f->n;
        if (of && aw) { op(c, OP_ITERCALL, 1); op(c, OP_AWAIT, 0); j = op1(c, OP_ITERUNWRAP, 0, 0); }
        else j = op1(c, of ? OP_ITERNEXT : OP_FORINNEXT, 0, 1);
        block_in(c, n->sc, &e);
        for (Var *v = n->sc ? n->sc->vars : NULL; v; v = v->next) v->ready = 0;
        if (n->a->t == S_VAR) assign_to(c, n->a->a->a, n->a->op); else assign_to(c, n->a, -1);
        loop_body(c, n->d);
        block_out(c, n->sc);
        patch_all(c, k.cont);
        op1(c, OP_JMP, top, 0);
        patch_all(c, k.brk);
        pop_ctl(c);
        if (of) {
            op(c, OP_ITERCLOSE, -2);
            int q = op1(c, OP_JMP, 0, 0);
            c->sp = sp + 2;
            label(c, j); op(c, OP_POP, -1); op(c, OP_POP, -1);
            label(c, q);
        } else { int q = op1(c, OP_JMP, 0, 0); label(c, j); label(c, q); op(c, OP_POP, -1); }
        (void)hf;
        pop_ctl(c);
        break;
    }
    case S_RETURN:
        if (n->a) ex(c, n->a); else op(c, OP_UNDEF, 1);
        if (c->ctl) {
            int need = 0;
            for (Ctl *q = c->ctl; q; q = q->up) need |= q->kind == CT_FINALLY || q->kind == CT_ITER;
            if (need) { int s = temp(c); op1(c, OP_INITLOC, s, -1); unwind(c, NULL, 0); op1(c, OP_GETLOC, s, 1); }
        }
        op1(c, OP_RET, 0, -1);
        break;
    case S_BREAK: case S_CONTINUE: {
        Ctl *t = c->ctl;
        int cont = n->t == S_CONTINUE;
        for (; t; t = t->up) {
            if (t->kind > CT_LABEL) continue;
            if (!is_undef(n->s)) { int hit = 0; for (int i = 0; i < t->nl; i++) hit |= t->labels[i] == n->s; if (hit && (!cont || t->kind == CT_LOOP)) break; }
            else if (t->kind == CT_LOOP || (t->kind == CT_SWITCH && !cont)) break;
        }
        if (!t) { bad(c, cont ? "continue outside of a loop" : "break outside of a loop", n->line); return; }
        unwind(c, t, cont);
        patch(c, cont ? &t->cont : &t->brk, op1(c, OP_JMP, 0, 0));
        break;
    }
    case S_THROW: ex(c, n->a); line_(c, n->line); op(c, OP_THROW, -1); break;
    case S_LABEL:
        if (c->nl < 4) c->labels[c->nl++] = n->s;
        if (n->a->t == S_FOR || n->a->t == S_FORIN || n->a->t == S_FOROF || n->a->t == S_WHILE || n->a->t == S_DO || n->a->t == S_LABEL) { st(c, n->a); c->nl = 0; break; }
        push_ctl(c, &k, CT_LABEL);
        st(c, n->a);
        patch_all(c, k.brk);
        pop_ctl(c);
        break;
    case S_SWITCH: {
        ex(c, n->a);
        int t = temp(c), dj = -1;
        op1(c, OP_INITLOC, t, -1);
        block_in(c, n->sc, &e);
        push_ctl(c, &k, CT_SWITCH);
        for (JN *q = n->b; q; q = q->next) hoisted(c, q->b);
        for (JN *q = n->b; q; q = q->next) if (q->a) { op1(c, OP_GETLOC, t, 1); ex(c, q->a); op(c, OP_SEQ, -1); q->p0 = op1(c, OP_JT, 0, -1); }
        dj = op1(c, OP_JMP, 0, 0);
        int deflt = 0;
        for (JN *q = n->b; q; q = q->next) { if (q->a) label(c, q->p0); else { label(c, dj); deflt = 1; } st_list(c, q->b); }
        if (!deflt) label(c, dj);
        patch_all(c, k.brk);
        pop_ctl(c);
        block_out(c, n->sc);
        break;
    }
    case S_TRY: {
        int env = temp(c), from, to, jend = -1, jend2 = -1, cfrom = 0, cto = 0;
        op1(c, OP_SAVEENV, env, 0);
        if (n->c) push_ctl(c, &k, CT_FINALLY);
        from = c->f->n;
        st(c, n->a);
        to = c->f->n;
        if (n->c) patch(c, &k.fin, op1(c, OP_GOSUB, 0, 0));
        jend = op1(c, OP_JMP, 0, 0);
        if (n->b) {
            handler(c, from, to, c->f->n, sp);
            depth(c, 1);                                   /* the exception */
            cfrom = c->f->n;
            op1(c, OP_LOADENV, env, 0);
            if (n->sc2) { block_in(c, n->sc2, &e); assign_to(c, n->d, VK_CATCH); } else op(c, OP_POP, -1);
            st(c, n->b);
            if (n->sc2) block_out(c, n->sc2);
            cto = c->f->n;
            if (n->c) patch(c, &k.fin, op1(c, OP_GOSUB, 0, 0));
            jend2 = op1(c, OP_JMP, 0, 0);
        }
        if (n->c) {
            pop_ctl(c);
            int at = c->f->n;
            handler(c, from, to, at, sp);
            if (n->b) handler(c, cfrom, cto, at, sp);
            c->sp = sp;
            depth(c, 1);
            op1(c, OP_LOADENV, env, 0);
            int keep = temp(c);                            /* not on the stack: the finally block must find it as high as from everywhere else */
            op1(c, OP_INITLOC, keep, -1);
            patch(c, &k.fin, op1(c, OP_GOSUB, 0, 0));
            op1(c, OP_GETLOC, keep, 1);
            op(c, OP_THROW, -1);
            patch_all(c, k.fin);                           /* the finally block: a subroutine, the way back is on the stack */
            depth(c, 1);
            op1(c, OP_LOADENV, env, 0);
            push_ctl(c, &x, CT_FINBODY);
            st(c, n->c);
            pop_ctl(c);
            op(c, OP_RETSUB, -1);
        }
        label(c, jend);
        if (jend2 >= 0) label(c, jend2);
        break;
    }
    case E_PROP:                                           /* a field, in the function that sets them */
        op(c, OP_THIS, 1);
        if (n->fl & FN_COMPUTED) ex(c, n->a); else op1(c, OP_CONST, konst(c, n->s), 1);
        if (n->b) ex_named(c, n->b, n->s); else op(c, OP_UNDEF, 1);
        op(c, OP_DEFELEM, -2); op(c, OP_POP, -1);
        break;
    default: bad(c, "Unexpected statement", n->line);
    }
    c->sp = sp;
}
Fn *js_compile(RT *rt, JN *prog, Src *src, int is_eval)
{
    Arena a = { rt->m, NULL, 0 };
    An an = { rt, &a, 0 };
    Scope *g = scope(&an, NULL, prog, 0);
    (void)is_eval;
    g->global = 1;
    prog->sc = NULL; prog->sc2 = g;
    hoist(&an, g, prog->b);
    lexicals(&an, g, prog->b, 1);
    if (!an.failed) walk_list(&an, g, prog->b);
    Fn *f = NULL;
    if (an.failed) { if (is_undef(rt->exc)) throw_err(rt, PR_SYNTAXERROR, "The script is nested too deeply"); }
    else { f = gen_fn(NULL, rt, &a, prog, UNDEF, src, 1); if (!f->n) f = NULL; }
    arena_free(&a);
    return f;
}
