/*
 * jsparse.c - JavaScript source (UTF-16) to a tree. ES2015 and later: let and
 * const, arrow functions, classes with fields and private names, templates,
 * destructuring, spread, generators, async functions, optional chaining,
 * ?? and **. Not there: modules (import, export), with, BigInt, decorators.
 */
#include "js.h"

enum { K_EOF, K_ID, K_KEY, K_NUM, K_STR, K_PUN, K_TPL, K_PRIV };
typedef struct { int k, line, nl, p0, p1, esc; JV s; double n; int c; int tail; JV raw; } Tk;       /* c: punctuation as a packed code, or the keyword */
typedef struct { RT *rt; Arena *a; const u16 *s; int n, at, line; Tk t; int prev_end; int in_fn, in_async, in_gen, strict, no_in, failed; } Ps;

#define C1(a) (a)
#define C2(a, b) ((a) | (b) << 8)
#define C3(a, b, c) ((a) | (b) << 8 | (c) << 16)
#define C4(a, b, c, d) ((a) | (b) << 8 | (c) << 16 | (d) << 24)
#define KEYS(X) X(break) X(case) X(catch) X(class) X(const) X(continue) X(debugger) X(default) X(delete) X(do) X(else) X(export) X(extends) X(finally) X(for) X(function) X(if) X(import) X(in) X(instanceof) X(new) X(return) X(super) X(switch) X(this) X(throw) X(try) X(typeof) X(var) X(void) X(while) X(with) X(null) X(true) X(false) X(enum)
enum { KW_none,
#define X(n) KW_##n,
KEYS(X)
#undef X
KW_COUNT };
static const char *const key_names[] = { "",
#define X(n) #n,
KEYS(X)
#undef X
};

static void *fail(Ps *p, const char *msg)
{
    if (!p->failed) { p->failed = 1; throw_err(p->rt, PR_SYNTAXERROR, "%s (line %d)", msg, p->t.line ? p->t.line : p->line); }
    p->t.k = K_EOF; p->t.c = 0;
    return NULL;
}
static int id_start(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '$' || c == '_' || (c >= 0xAA && c != 0xD7 && c != 0xF7 && !(c >= 0x2000 && c <= 0x206F) && c != 0xFEFF && c != 0x3000 && c != 0x1680); }
static int id_part(int c) { return id_start(c) || (c >= '0' && c <= '9') || c == 0x200C || c == 0x200D; }
static int white(int c) { return c == ' ' || c == '\t' || c == 0xB || c == 0xC || c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000; }
static int nline(int c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }
static int hexd(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static int peekc(Ps *p, int d) { return p->at + d < p->n ? p->s[p->at + d] : 0; }

typedef struct { u16 b[256]; u16 *p; int n, cap; Ps *ps; } U16B;
static void uput(U16B *b, int c)
{
    if (!b->p) { b->p = b->b; b->cap = 256; }
    if (b->n >= b->cap) { u16 *x = aa(b->ps->a, (size_t)b->cap * 4); memcpy(x, b->p, (size_t)b->n * 2); b->p = x; b->cap *= 2; }
    b->p[b->n++] = (u16)c;
}
static void uput32(U16B *b, u32 c) { if (c >= 0x10000) { c -= 0x10000; uput(b, (int)(0xD800 + (c >> 10))); uput(b, (int)(0xDC00 + (c & 1023))); } else uput(b, (int)c); }
/* \uXXXX or \u{...}, p->at after the 'u'; -1: bad */
static int uni_esc(Ps *p)
{
    int v = 0;
    if (peekc(p, 0) == '{') {
        p->at++;
        while (p->at < p->n && p->s[p->at] != '}') { int h = hexd(p->s[p->at++]); if (h < 0 || v > 0x10FFFF) return -1; v = v * 16 + h; }
        p->at++;
        return v > 0x10FFFF ? -1 : v;
    }
    for (int i = 0; i < 4; i++) { int h = hexd(peekc(p, 0)); if (h < 0) return -1; v = v * 16 + h; p->at++; }
    return v;
}
/* one escape of a string or template, p->at after the backslash; 0: bad */
static int esc(Ps *p, U16B *b, int tpl)
{
    int c = peekc(p, 0);
    if (p->at >= p->n) return 0;
    p->at++;
    switch (c) {
    case 'n': uput(b, '\n'); break; case 't': uput(b, '\t'); break; case 'r': uput(b, '\r'); break; case 'b': uput(b, 8); break; case 'f': uput(b, 12); break; case 'v': uput(b, 11); break;
    case 'x': { int h = hexd(peekc(p, 0)), l = hexd(peekc(p, 1)); if (h < 0 || l < 0) return 0; p->at += 2; uput(b, h * 16 + l); break; }
    case 'u': { int v = uni_esc(p); if (v < 0) return 0; uput32(b, (u32)v); break; }
    case '\r': if (peekc(p, 0) == '\n') p->at++; p->line++; break;
    case '\n': case 0x2028: case 0x2029: p->line++; break;
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
        if (c == '0' && !(peekc(p, 0) >= '0' && peekc(p, 0) <= '9')) { uput(b, 0); break; }
        if (tpl) return 0;
        { int v = c - '0'; for (int i = 0; i < 2 && peekc(p, 0) >= '0' && peekc(p, 0) <= '7' && v * 8 + peekc(p, 0) - '0' < 256; i++) v = v * 8 + p->s[p->at++] - '0'; uput(b, v); }
        break;
    default: uput(b, c);
    }
    return 1;
}
static void template_chunk(Ps *p)                          /* p->at after ` or }: up to the next ${ or ` */
{
    U16B b, r;
    b.p = r.p = NULL; b.n = r.n = 0; b.ps = r.ps = p;
    int bad = 0;
    p->t.k = K_TPL; p->t.tail = 0;
    for (;;) {
        if (p->at >= p->n) { fail(p, "Unterminated template"); return; }
        int c = p->s[p->at++];
        if (c == '`') { p->t.tail = 1; break; }
        if (c == '$' && peekc(p, 0) == '{') { p->at++; break; }
        if (c == '\\') { int from = p->at - 1; if (!esc(p, &b, 1)) bad = 1; for (int i = from; i < p->at && i < p->n; i++) uput(&r, p->s[i]); continue; }
        if (c == '\r') { if (peekc(p, 0) == '\n') p->at++; c = '\n'; }
        if (c == '\n') p->line++;
        uput(&b, c); uput(&r, c);
    }
    p->t.s = bad ? UNDEF : intern_u16(p->rt, b.p ? b.p : b.b, b.n);
    p->t.raw = intern_u16(p->rt, r.p ? r.p : r.b, r.n);
    p->t.p1 = p->at;
}
static void next(Ps *p)
{
    Tk *t = &p->t;
    if (p->failed) return;
    p->prev_end = t->p1;
    t->nl = 0; t->esc = 0; t->s = UNDEF; t->c = 0;
    for (;;) {                                             /* blanks and comments */
        int c = peekc(p, 0);
        if (p->at >= p->n) break;
        if (nline(c)) { if (c == '\r' && peekc(p, 1) == '\n') p->at++; p->at++; p->line++; t->nl = 1; }
        else if (white(c)) p->at++;
        else if (c == '/' && peekc(p, 1) == '/') { while (p->at < p->n && !nline(p->s[p->at])) p->at++; }
        else if (c == '/' && peekc(p, 1) == '*') { p->at += 2; while (p->at < p->n && !(p->s[p->at] == '*' && peekc(p, 1) == '/')) { if (nline(p->s[p->at])) { if (p->s[p->at] == '\n') p->line++; t->nl = 1; } p->at++; } p->at += 2; }
        else if (c == '<' && peekc(p, 1) == '!' && peekc(p, 2) == '-' && peekc(p, 3) == '-') { while (p->at < p->n && !nline(p->s[p->at])) p->at++; }
        else if (c == '-' && peekc(p, 1) == '-' && peekc(p, 2) == '>' && (t->nl || !p->prev_end)) { while (p->at < p->n && !nline(p->s[p->at])) p->at++; }
        else break;
    }
    if (p->at > p->n) p->at = p->n;
    t->line = p->line; t->p0 = p->at;
    int c = peekc(p, 0);
    if (p->at >= p->n) { t->k = K_EOF; t->p1 = p->at; return; }
    int priv = c == '#' && (id_start(peekc(p, 1)) || peekc(p, 1) == '\\');
    if (id_start(c) || c == '\\' || priv) {
        U16B b;
        b.p = NULL; b.n = 0; b.ps = p;
        if (priv) { uput(&b, '#'); p->at++; }
        while (p->at < p->n) {
            c = p->s[p->at];
            if (id_part(c)) { uput(&b, c); p->at++; }
            else if (c == '\\' && peekc(p, 1) == 'u') { p->at += 2; int v = uni_esc(p); if (v < 0 || !id_part(v)) { fail(p, "Bad character escape"); return; } uput32(&b, (u32)v); t->esc = 1; }
            else break;
        }
        if (!b.n) { fail(p, "Unexpected character"); return; }
        t->k = priv ? K_PRIV : K_ID; t->p1 = p->at;
        if (!priv && b.n <= 10 && b.b[0] >= 'a') {
            char q[12];
            int i = 0;
            while (i < b.n && b.b[i] < 128) { q[i] = (char)b.b[i]; i++; }
            q[i] = 0;
            if (i == b.n) for (int k = 1; k < KW_COUNT; k++) if (key_names[k][0] == q[0] && !strcmp(key_names[k], q)) { t->k = K_KEY; t->c = k; break; }
        }
        t->s = intern_u16(p->rt, b.p, b.n);
        return;
    }
    if ((c >= '0' && c <= '9') || (c == '.' && peekc(p, 1) >= '0' && peekc(p, 1) <= '9')) {
        char q[400];
        int k = 0, l = lower(peekc(p, 1));
        t->k = K_NUM;
        if (c == '0' && (l == 'x' || l == 'o' || l == 'b')) {
            int rad = l == 'x' ? 16 : l == 'o' ? 8 : 2, any = 0;
            double v = 0;
            p->at += 2;
            for (;;) { int h = hexd(peekc(p, 0)); if (peekc(p, 0) == '_') { p->at++; continue; } if (h < 0 || h >= rad || p->at >= p->n) break; v = v * rad + h; any = 1; p->at++; }
            if (!any) { fail(p, "Bad number"); return; }
            t->n = v;
        } else if (c == '0' && peekc(p, 1) >= '0' && peekc(p, 1) <= '7') { double v = 0; while (peekc(p, 0) >= '0' && peekc(p, 0) <= '7') v = v * 8 + p->s[p->at++] - '0'; t->n = v; }
        else {
            int dot = 0, ex = 0;
            for (; p->at < p->n; p->at++) {
                c = p->s[p->at];
                if (c == '_') continue;
                if (c == '.' && !dot && !ex) dot = 1; else if ((c | 32) == 'e' && !ex && k) ex = 1; else if ((c == '+' || c == '-') && k && (q[k - 1] | 32) == 'e') {} else if (c < '0' || c > '9') break;
                if (k < 390) q[k++] = (char)c;
            }
            q[k] = 0;
            t->n = strtod(q, NULL);
        }
        if (peekc(p, 0) == 'n' && !id_part(peekc(p, 1))) p->at++;      /* BigInt literals are taken as numbers */
        t->p1 = p->at;
        if (id_start(peekc(p, 0))) fail(p, "Bad number");
        return;
    }
    if (c == '"' || c == '\'') {
        U16B b;
        b.p = NULL; b.n = 0; b.ps = p;
        p->at++;
        for (;;) {
            if (p->at >= p->n || p->s[p->at] == '\n' || p->s[p->at] == '\r') { fail(p, "Unterminated string"); return; }
            int d = p->s[p->at++];
            if (d == c) break;
            if (d == '\\') { t->esc = 1; if (!esc(p, &b, 0)) { fail(p, "Bad escape in a string"); return; } } else uput(&b, d);
        }
        t->k = K_STR; t->p1 = p->at;
        t->s = intern_u16(p->rt, b.p ? b.p : b.b, b.n);
        return;
    }
    if (c == '`') { p->at++; template_chunk(p); return; }
    static const char *const puns[] = { ">>>=", "...", "===", "!==", "**=", "<<=", ">>=", ">>>", "&&=", "||=", "??=", "=>", "==", "!=", "<=", ">=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<", ">>", "**" };
    t->k = K_PUN;
    for (int i = 0; i < COUNT(puns); i++) {
        int l = (int)strlen(puns[i]), ok = 1;
        for (int j = 0; j < l && ok; j++) ok = peekc(p, j) == puns[i][j];
        if (ok && !strcmp(puns[i], "?.") && peekc(p, 2) >= '0' && peekc(p, 2) <= '9') continue;
        if (ok) { for (int j = 0; j < l; j++) t->c |= puns[i][j] << (8 * j); p->at += l; t->p1 = p->at; return; }
    }
    if (c < 128 && strchr("{}()[];,<>+-*/%&|^!~?:=.@", c)) { t->c = c; p->at++; t->p1 = p->at; return; }
    fail(p, "Unexpected character");
}
static int is_p(Ps *p, int c) { return p->t.k == K_PUN && p->t.c == c; }
static int is_k(Ps *p, int k) { return p->t.k == K_KEY && p->t.c == k && !p->t.esc; }
static int is_id(Ps *p, int atom) { return p->t.k == K_ID && p->t.s == p->rt->atom[atom] && !p->t.esc; }
static int eat(Ps *p, int c) { if (is_p(p, c)) { next(p); return 1; } return 0; }
static int need(Ps *p, int c) { if (is_p(p, c)) { next(p); return 1; } char m[60]; snprintf(m, sizeof m, "Expected '%c'", c & 255); fail(p, p->t.k == K_EOF ? "Unexpected end of the script" : m); return 0; }
static JN *nn(Ps *p, int t) { JN *n = aa(p->a, sizeof *n); n->t = (u8)t; n->line = p->t.line; n->s = UNDEF; n->p0 = p->t.p0; return n; }
static void semi(Ps *p) { if (is_p(p, ';')) { next(p); return; } if (is_p(p, '}') || p->t.k == K_EOF || p->t.nl) return; fail(p, "Unexpected token"); }

static JN *assign(Ps *p);
static JN *expr(Ps *p);
static JN *stmt(Ps *p);
static JN *unary(Ps *p);
static JN *function(Ps *p, int fl);
static JN *klass(Ps *p, int decl);
static JN *block(Ps *p);
static JN *binding(Ps *p);
#define DEEP(p) if (!stack_ok(p->rt->m)) return fail(p, "The script is nested too deeply")

/* an expression that turns out to be a pattern: a = 1 inside becomes a default */
static int to_pattern(Ps *p, JN *n, int decl)
{
    if (!n) return 0;
    switch (n->t) {
    case E_ID: return 1;
    case E_MEM: case E_IDX: if (decl) break; return 1;
    case E_DEF: return to_pattern(p, n->a, decl);
    case E_ASSIGN: if (n->op != '=') break; n->t = E_DEF; return to_pattern(p, n->a, decl);
    case E_ARR: for (JN *e = n->a; e; e = e->next) if (e->t != E_HOLE && !to_pattern(p, e->t == E_SPREAD ? e->a : e, decl)) return 0; return 1;
    case E_OBJ: for (JN *e = n->a; e; e = e->next) { if (e->t == E_SPREAD) { if (!to_pattern(p, e->a, decl)) return 0; } else if (e->t != E_PROP || (e->fl & (FN_GET | FN_SET | FN_METHOD)) || !to_pattern(p, e->b, decl)) { fail(p, "Bad destructuring"); return 0; } } return 1;
    }
    fail(p, "Bad assignment target");
    return 0;
}
static int directive(Ps *p, JN *s)                         /* "use strict" */
{
    if (!s || s->t != S_EXPR || !s->a || s->a->t != E_STR) return 0;
    JStr *q = flat(p->rt, STR(s->a->s));
    static const char u[] = "use strict";
    if (q->len != 10) return 0;
    for (int i = 0; i < 10; i++) if (q->s[i] != u[i]) return 0;
    return 1;
}
static JN *fn_body(Ps *p, JN *f)                           /* after the parameters */
{
    int gen = p->in_gen, as = p->in_async, fn = p->in_fn, st = p->strict, ni = p->no_in;
    p->in_gen = (f->fl & FN_GEN) != 0; p->in_async = (f->fl & FN_ASYNC) != 0; p->in_fn = 1; p->no_in = 0;
    if (!is_p(p, '{')) { fail(p, "Expected '{'"); return NULL; }
    next(p);
    JN **at = &f->b;
    int dir = 1;
    while (!is_p(p, '}') && !p->failed) {
        if (p->t.k == K_EOF) return fail(p, "Unexpected end of the script");
        JN *s = stmt(p);
        if (!s) return NULL;
        if (dir && s->t == S_EXPR && s->a && s->a->t == E_STR) { if (directive(p, s)) p->strict = 1; } else dir = 0;
        *at = s; at = &s->next;
    }
    if (p->strict) f->fl |= FN_STRICT;
    p->in_gen = gen; p->in_async = as; p->in_fn = fn; p->strict = st; p->no_in = ni;
    f->p1 = p->t.p1;
    next(p);
    return p->failed ? NULL : f;
}
static JN *params(Ps *p, JN *f)                            /* ( ... ) */
{
    JN **at = &f->a;
    int simple = 1;
    if (!need(p, '(')) return NULL;
    int gen = p->in_gen, as = p->in_async;
    p->in_gen = (f->fl & FN_GEN) != 0; p->in_async = (f->fl & FN_ASYNC) != 0;
    while (!is_p(p, ')')) {
        JN *e;
        if (eat(p, C3('.', '.', '.'))) { e = nn(p, E_SPREAD); e->a = binding(p); if (!e->a) return NULL; simple = 0; }
        else {
            e = binding(p);
            if (!e) return NULL;
            if (e->t != E_ID) simple = 0;
            if (is_p(p, '=')) { JN *d = nn(p, E_DEF); next(p); d->a = e; d->b = assign(p); if (!d->b) return NULL; e = d; simple = 0; }
        }
        *at = e; at = &e->next;
        if (e->t == E_SPREAD) break;
        if (!eat(p, ',')) break;
    }
    p->in_gen = gen; p->in_async = as;
    if (simple) f->fl |= FN_SIMPLE;
    return need(p, ')') ? f : NULL;
}
static JN *arrow(Ps *p, JN *args, int async, int line, int p0)      /* args: a list of expressions; the token is => */
{
    JN *f = nn(p, E_FUNC);
    f->line = line; f->p0 = p0;
    f->fl = (u16)(FN_ARROW | FN_EXPR | (async ? FN_ASYNC : 0) | (p->strict ? FN_STRICT : 0));
    int simple = 1;
    for (JN *e = args; e; e = e->next) { JN *q = e->t == E_SPREAD ? e->a : e; if (e->t != E_ID) simple = 0; if (!to_pattern(p, q, 1)) return NULL; }
    if (simple) f->fl |= FN_SIMPLE;
    f->a = args;
    if (p->t.nl) return fail(p, "Unexpected line break before =>");
    next(p);
    if (is_p(p, '{')) return fn_body(p, f);
    int gen = p->in_gen, as = p->in_async, fn = p->in_fn;
    p->in_gen = 0; p->in_async = async; p->in_fn = 1;
    JN *r = nn(p, S_RETURN);
    r->a = assign(p);
    p->in_gen = gen; p->in_async = as; p->in_fn = fn;
    f->b = r;
    f->p1 = p->prev_end;
    return r->a ? f : NULL;
}
static JN *function(Ps *p, int fl)                         /* the token after "function" */
{
    JN *f = nn(p, E_FUNC);
    f->fl = (u16)(fl | (p->strict ? FN_STRICT : 0));
    if (eat(p, '*')) f->fl |= FN_GEN;
    if (p->t.k == K_ID) { f->s = p->t.s; next(p); }
    if (!params(p, f)) return NULL;
    return fn_body(p, f);
}
/* a property name: sets n->s, or n->a and FN_COMPUTED */
static int prop_name(Ps *p, JN *n)
{
    Tk *t = &p->t;
    if (t->k == K_ID || t->k == K_KEY || t->k == K_STR || t->k == K_PRIV) { n->s = t->s; next(p); return 1; }
    if (t->k == K_NUM) { JV k = to_key(p->rt, mk_num(t->n)); n->s = k; next(p); return 1; }
    if (eat(p, '[')) { int ni = p->no_in; p->no_in = 0; n->a = assign(p); p->no_in = ni; n->fl |= FN_COMPUTED; return n->a && need(p, ']'); }
    fail(p, "Expected a property name");
    return 0;
}
static JN *method(Ps *p, int fl) { JN *f = nn(p, E_FUNC); f->fl = (u16)(fl | FN_METHOD | FN_EXPR | (p->strict ? FN_STRICT : 0)); if (!params(p, f)) return NULL; return fn_body(p, f); }
/* a method, getter, setter or plain name inside of { } or a class; returns the member with its flags */
static JN *member(Ps *p, int cls)
{
    JN *m = nn(p, E_PROP);
    int fl = 0, p0 = p->t.p0;
    if (cls && p->t.k == K_ID && p->t.s == p->rt->atom[A_static_]) {
        JV s = p->t.s;
        next(p);
        if (is_p(p, '(') || is_p(p, '=') || is_p(p, ';') || is_p(p, '}')) { m->s = s; goto named; }
        m->fl |= FN_STATIC;
        if (is_p(p, '{')) { JN *f = nn(p, E_FUNC); f->fl = FN_METHOD | FN_EXPR | FN_STRICT | FN_SIMPLE; m->b = fn_body(p, f); m->op = 'b'; return m->b ? m : NULL; }
    }
    if (p->t.k == K_ID && (is_id(p, A_get) || is_id(p, A_set) || is_id(p, A_async))) {
        JV s = p->t.s;
        int w = s == p->rt->atom[A_get] ? FN_GET : s == p->rt->atom[A_set] ? FN_SET : FN_ASYNC;
        next(p);
        if (is_p(p, '(') || is_p(p, ',') || is_p(p, ':') || is_p(p, '}') || is_p(p, '=') || is_p(p, ';') || (cls && p->t.nl && w == FN_ASYNC)) { m->s = s; goto named; }
        fl = w;
    }
    if (eat(p, '*')) fl |= FN_GEN;
    { Tk was = p->t; if (!prop_name(p, m)) return NULL; m->op = was.k == K_ID ? 'i' : 0; }
named:
    if (fl || is_p(p, '(')) {
        m->fl |= (u16)((fl & (FN_GET | FN_SET)) | (fl & (FN_GET | FN_SET) ? 0 : FN_METHOD));
        m->b = method(p, fl);
        if (!m->b) return NULL;
        m->b->p0 = p0;
        m->op = 'm';
    }
    return m;
}
static JN *object(Ps *p)
{
    JN *o = nn(p, E_OBJ), **at = &o->a;
    next(p);
    while (!is_p(p, '}')) {
        JN *m;
        if (is_p(p, C3('.', '.', '.'))) { m = nn(p, E_SPREAD); next(p); m->a = assign(p); if (!m->a) return NULL; }
        else {
            int kid = p->t.k;
            m = member(p, 0);
            if (!m) return NULL;
            if (m->op != 'm') {
                if (eat(p, ':')) { m->op = 0; m->b = assign(p); if (!m->b) return NULL; }
                else {                                     /* {a} or, in a pattern, {a = 1} */
                    if (kid != K_ID) return fail(p, "Expected ':'");
                    JN *id = nn(p, E_ID);
                    id->s = m->s; id->line = m->line;
                    m->b = id; m->op = 's';
                    if (is_p(p, '=')) { JN *d = nn(p, E_ASSIGN); next(p); d->op = '='; d->a = id; d->b = assign(p); if (!d->b) return NULL; m->b = d; }
                }
            }
        }
        *at = m; at = &m->next;
        if (!eat(p, ',')) break;
    }
    return need(p, '}') ? o : NULL;
}
static JN *klass(Ps *p, int decl)
{
    JN *c = nn(p, decl ? S_CLASS : E_CLASS), **at = &c->c;
    int st = p->strict;
    next(p);
    p->strict = 1;
    if (p->t.k == K_ID) { c->s = p->t.s; next(p); } else if (decl) return fail(p, "A class needs a name");
    if (is_k(p, KW_extends)) { next(p); c->a = unary(p); if (!c->a) return NULL; }
    if (!need(p, '{')) return NULL;
    while (!is_p(p, '}')) {
        if (eat(p, ';')) continue;
        if (p->t.k == K_EOF) return fail(p, "Unexpected end of the script");
        JN *m = member(p, 1);
        if (!m) return NULL;
        if (m->op != 'm' && m->op != 'b') {                /* a field */
            m->op = 'f';
            if (eat(p, '=')) {                             /* its value is a small method: "this" is the object */
                JN *f = nn(p, E_FUNC), *r = nn(p, S_RETURN);
                f->fl = FN_METHOD | FN_EXPR | FN_STRICT | FN_SIMPLE;
                int g = p->in_gen, as = p->in_async, fn = p->in_fn;
                p->in_gen = p->in_async = 0; p->in_fn = 1;
                r->a = assign(p);
                p->in_gen = g; p->in_async = as; p->in_fn = fn;
                if (!r->a) return NULL;
                f->b = r; f->p1 = p->prev_end; m->b = f;
            }
            semi(p);
        } else if (m->op == 'm' && !(m->fl & (FN_STATIC | FN_GET | FN_SET | FN_COMPUTED)) && m->s == p->rt->atom[A_constructor]) { m->b->fl |= FN_CTOR | (c->a ? FN_DERIVED : 0); c->b = m->b; continue; }
        *at = m; at = &m->next;
    }
    p->strict = st;
    c->p1 = p->t.p1;
    next(p);
    return p->failed ? NULL : c;
}
static JN *template(Ps *p, JN *tag)                        /* the token is the first chunk: list of E_STR (s, raw in a->s) and expressions */
{
    JN *n = nn(p, tag ? E_TAGGED : E_TPL), **at = &n->b;
    n->a = tag;
    for (;;) {
        JN *s = nn(p, E_STR);
        s->s = p->t.s;
        s->a = nn(p, E_STR); s->a->s = p->t.raw;
        if (!tag && is_undef(s->s)) return fail(p, "Bad escape in a template");
        *at = s; at = &s->next;
        if (p->t.tail) break;
        next(p);
        int ni = p->no_in;
        p->no_in = 0;
        JN *e = expr(p);
        p->no_in = ni;
        if (!e) return NULL;
        if (!is_p(p, '}')) return fail(p, "Expected '}'");
        p->at = p->t.p1;
        template_chunk(p);
        if (p->failed) return NULL;
        if (e->t == E_STR || e->next) { JN *w = nn(p, E_SEQ); w->a = e; e = w; }      /* so that expressions and chunks can be told apart */
        *at = e; at = &e->next;
    }
    next(p);
    return n;
}
static JN *regex(Ps *p)
{
    int i = p->t.p0 + 1, in = 0;
    while (i < p->n) { int c = p->s[i]; if (nline(c)) return fail(p, "Unterminated regular expression"); if (c == '\\') i++; else if (c == '[') in = 1; else if (c == ']') in = 0; else if (c == '/' && !in) break; i++; }
    if (i >= p->n) return fail(p, "Unterminated regular expression");
    JN *n = nn(p, E_REGEX);
    n->s = intern_u16(p->rt, p->s + p->t.p0 + 1, i - p->t.p0 - 1);
    int f = ++i;
    while (i < p->n && id_part(p->s[i])) i++;
    n->a = nn(p, E_STR); n->a->s = intern_u16(p->rt, p->s + f, i - f);
    p->at = i; p->t.p1 = i;
    next(p);
    return n;
}
static JN *arguments_(Ps *p)                               /* ( a, ...b ): an E_ARGS node */
{
    JN *l = nn(p, E_ARGS), **at = &l->a;
    int ni = p->no_in;
    p->no_in = 0;
    next(p);
    while (!is_p(p, ')')) {
        JN *e;
        if (is_p(p, C3('.', '.', '.'))) { e = nn(p, E_SPREAD); next(p); e->a = assign(p); if (!e->a) return NULL; l->fl = 1; } else e = assign(p);
        if (!e) return NULL;
        *at = e; at = &e->next;
        l->n++;
        if (!eat(p, ',')) break;
    }
    p->no_in = ni;
    return need(p, ')') ? l : NULL;
}
static JN *primary(Ps *p)
{
    Tk *t = &p->t;
    JN *n;
    DEEP(p);
    switch (t->k) {
    case K_NUM: n = nn(p, E_NUM); n->n = t->n; next(p); return n;
    case K_STR: n = nn(p, E_STR); n->s = t->s; if (t->esc) n->fl = 1; next(p); return n;
    case K_TPL: return template(p, NULL);
    case K_PRIV: n = nn(p, E_STR); n->s = t->s; next(p); if (!is_k(p, KW_in)) return fail(p, "Unexpected private name"); return n;       /* #x in obj */
    case K_ID: {
        int line = t->line, p0 = t->p0;
        if (is_id(p, A_async)) {
            int save = p->at, sl = p->line;
            Tk st = *t;
            next(p);
            if (is_k(p, KW_function) && !t->nl) { next(p); JN *f = function(p, FN_ASYNC | FN_EXPR); if (f) f->p0 = p0; return f; }
            if (t->k == K_ID && !t->nl) { JN *a = nn(p, E_ID); a->s = t->s; next(p); if (!is_p(p, C2('=', '>'))) return fail(p, "Unexpected token"); return arrow(p, a, 1, line, p0); }
            if (is_p(p, '(') && !t->nl) { int as = p->in_async; JN *a = arguments_(p); p->in_async = as; if (!a) return NULL; if (is_p(p, C2('=', '>'))) return arrow(p, a->a, 1, line, p0); JN *c = nn(p, E_CALL); c->a = nn(p, E_ID); c->a->s = st.s; c->b = a; return c; }
            p->at = save; p->line = sl; *t = st;
        }
        n = nn(p, E_ID); n->s = t->s;
        next(p);
        if (is_p(p, C2('=', '>')) && !t->nl) return arrow(p, n, 0, line, p0);
        return n;
    }
    case K_KEY:
        switch (t->c) {
        case KW_this: n = nn(p, E_THIS); next(p); return n;
        case KW_null: n = nn(p, E_NULL); next(p); return n;
        case KW_true: n = nn(p, E_TRUE); next(p); return n;
        case KW_false: n = nn(p, E_FALSE); next(p); return n;
        case KW_function: { int p0 = t->p0; next(p); n = function(p, FN_EXPR); if (n) n->p0 = p0; return n; }
        case KW_class: return klass(p, 0);
        case KW_super: n = nn(p, E_SUPER); next(p); if (!is_p(p, '(') && !is_p(p, '.') && !is_p(p, '[')) return fail(p, "Unexpected super"); return n;
        case KW_new: {
            n = nn(p, E_NEW);
            next(p);
            if (eat(p, '.')) { if (!is_id(p, A_target)) return fail(p, "Unexpected token"); next(p); n->t = E_NEWT; return n; }
            n->a = is_k(p, KW_new) ? primary(p) : primary(p);
            if (!n->a) return NULL;
            for (;;) {
                if (is_p(p, '.')) { next(p); if (t->k != K_ID && t->k != K_KEY && t->k != K_PRIV) return fail(p, "Expected a name"); JN *m = nn(p, E_MEM); m->a = n->a; m->s = t->s; next(p); n->a = m; }
                else if (is_p(p, '[')) { JN *m = nn(p, E_IDX); int ni = p->no_in; p->no_in = 0; next(p); m->a = n->a; m->b = expr(p); p->no_in = ni; if (!m->b || !need(p, ']')) return NULL; n->a = m; }
                else break;
            }
            if (is_p(p, '(')) { n->b = arguments_(p); if (!n->b) return NULL; }
            return n;
        }
        case KW_import: return fail(p, "import is not supported");
        }
        break;
    case K_PUN:
        switch (t->c) {
        case '(': {
            int line = t->line, p0 = t->p0, bad = 0, ni = p->no_in;
            JN *list = NULL, **at = &list;
            next(p);
            p->no_in = 0;
            while (!is_p(p, ')')) {
                JN *e;
                if (is_p(p, C3('.', '.', '.'))) { e = nn(p, E_SPREAD); next(p); e->a = binding(p); if (!e->a) return NULL; bad = 1; } else e = assign(p);
                if (!e) return NULL;
                *at = e; at = &e->next;
                if (!eat(p, ',')) break;
                if (is_p(p, ')')) bad = 1;
            }
            p->no_in = ni;
            if (!need(p, ')')) return NULL;
            if (is_p(p, C2('=', '>'))) return arrow(p, list, 0, line, p0);
            if (!list || bad) return fail(p, "Unexpected token ')'");
            n = nn(p, E_SEQ); n->a = list; n->line = line;     /* also for one: "(a) = 1" and "(a, b)" */
            return list->next ? n : (list->t == E_ID || list->t == E_MEM || list->t == E_IDX || (list->t == E_FUNC && !(list->fl & FN_ARROW)) || list->t == E_CLASS) ? list : n;
        }
        case '[': {
            JN **at;
            int ni = p->no_in;
            n = nn(p, E_ARR); at = &n->a;
            p->no_in = 0;
            next(p);
            while (!is_p(p, ']')) {
                JN *e;
                if (is_p(p, ',')) { e = nn(p, E_HOLE); next(p); *at = e; at = &e->next; continue; }
                if (is_p(p, C3('.', '.', '.'))) { e = nn(p, E_SPREAD); next(p); e->a = assign(p); if (!e->a) return NULL; } else e = assign(p);
                if (!e) return NULL;
                *at = e; at = &e->next;
                if (!eat(p, ',')) break;
            }
            p->no_in = ni;
            return need(p, ']') ? n : NULL;
        }
        case '{': { int ni = p->no_in; p->no_in = 0; n = object(p); p->no_in = ni; return n; }
        case '/': case C2('/', '='): return regex(p);
        }
    }
    return fail(p, t->k == K_EOF ? "Unexpected end of the script" : "Unexpected token");
}
static JN *postfix(Ps *p)
{
    Tk *t = &p->t;
    JN *n = primary(p);
    int chain = 0;
    while (n) {
        if (n->t == E_FUNC && (n->fl & FN_ARROW)) return n;
        if (is_p(p, '.') || is_p(p, C2('?', '.'))) {
            int opt = t->c != '.';
            next(p);
            chain |= opt;
            if (opt && (is_p(p, '(') || is_p(p, '['))) {
                if (is_p(p, '(')) { JN *c = nn(p, E_CALL); c->a = n; c->b = arguments_(p); if (!c->b) return NULL; c->fl = FN_OPT; n = c; }
                else { JN *m = nn(p, E_IDX); int ni = p->no_in; p->no_in = 0; next(p); m->a = n; m->b = expr(p); p->no_in = ni; if (!m->b || !need(p, ']')) return NULL; m->fl = FN_OPT; n = m; }
                continue;
            }
            if (t->k != K_ID && t->k != K_KEY && t->k != K_PRIV) return fail(p, "Expected a name after '.'");
            JN *m = nn(p, E_MEM);
            m->a = n; m->s = t->s; m->fl = opt ? FN_OPT : 0;
            next(p);
            n = m;
        } else if (is_p(p, '[')) { JN *m = nn(p, E_IDX); int ni = p->no_in; p->no_in = 0; next(p); m->a = n; m->b = expr(p); p->no_in = ni; if (!m->b || !need(p, ']')) return NULL; n = m; }
        else if (is_p(p, '(')) { JN *c = nn(p, E_CALL); c->a = n; c->b = arguments_(p); if (!c->b) return NULL; n = c; }
        else if (t->k == K_TPL) { n = template(p, n); }
        else break;
    }
    if (n && chain) { JN *c = nn(p, E_CHAIN); c->a = n; n = c; }
    if (n && !t->nl && (is_p(p, C2('+', '+')) || is_p(p, C2('-', '-')))) {
        if (n->t != E_ID && n->t != E_MEM && n->t != E_IDX) return fail(p, "Bad operand of ++ or --");
        JN *u = nn(p, E_UPD); u->op = (u8)t->c; u->fl = 1; u->a = n; next(p); n = u;
    }
    return n;
}
static JN *unary(Ps *p)
{
    Tk *t = &p->t;
    DEEP(p);
    if (t->k == K_PUN && (t->c == '!' || t->c == '~' || t->c == '+' || t->c == '-')) {
        JN *u = nn(p, E_UN);
        u->op = (u8)t->c; next(p); u->a = unary(p);
        if (!u->a) return NULL;
        if (u->op == '-' && u->a->t == E_NUM) { u->a->n = -u->a->n; return u->a; }
        return u;
    }
    if (is_p(p, C2('+', '+')) || is_p(p, C2('-', '-'))) { JN *u = nn(p, E_UPD); u->op = (u8)t->c; next(p); u->a = unary(p); if (!u->a) return NULL; if (u->a->t != E_ID && u->a->t != E_MEM && u->a->t != E_IDX) return fail(p, "Bad operand of ++ or --"); return u; }
    if (t->k == K_KEY && (t->c == KW_typeof || t->c == KW_void || t->c == KW_delete)) { JN *u = nn(p, E_UN); u->op = t->c == KW_typeof ? 't' : t->c == KW_void ? 'v' : 'd'; next(p); u->a = unary(p); return u->a ? u : NULL; }
    if (p->in_async && t->k == K_ID && STR(t->s)->len == 5 && t->s == intern_c(p->rt, "await")) { JN *u = nn(p, E_AWAIT); next(p); u->a = unary(p); return u->a ? u : NULL; }
    return postfix(p);
}
static int prec(Ps *p)
{
    Tk *t = &p->t;
    if (t->k == K_KEY) return t->c == KW_instanceof ? 9 : t->c == KW_in && !p->no_in ? 9 : 0;
    if (t->k != K_PUN) return 0;
    switch (t->c) {
    case C2('?', '?'): return 1; case C2('|', '|'): return 2; case C2('&', '&'): return 3; case '|': return 4; case '^': return 5; case '&': return 6;
    case C2('=', '='): case C2('!', '='): case C3('=', '=', '='): case C3('!', '=', '='): return 8;
    case '<': case '>': case C2('<', '='): case C2('>', '='): return 9; case C2('<', '<'): case C2('>', '>'): case C3('>', '>', '>'): return 10;
    case '+': case '-': return 11; case '*': case '/': case '%': return 12; case C2('*', '*'): return 13;
    }
    return 0;
}
static int bin_op(int k, int c)
{
    if (k == K_KEY) return c == KW_in ? OP_IN : OP_INSTANCEOF;
    switch (c) {
    case '|': return OP_BOR; case '^': return OP_BXOR; case '&': return OP_BAND; case C2('=', '='): return OP_EQ; case C2('!', '='): return OP_NE; case C3('=', '=', '='): return OP_SEQ; case C3('!', '=', '='): return OP_SNE;
    case '<': return OP_LT; case '>': return OP_GT; case C2('<', '='): return OP_LE; case C2('>', '='): return OP_GE; case C2('<', '<'): return OP_SHL; case C2('>', '>'): return OP_SHR; case C3('>', '>', '>'): return OP_USHR;
    case '+': return OP_ADD; case '-': return OP_SUB; case '*': return OP_MUL; case '/': return OP_DIV; case '%': return OP_MOD; case C2('*', '*'): return OP_EXP;
    }
    return OP_ADD;
}
static JN *binary(Ps *p, int min)
{
    JN *l = unary(p);
    while (l) {
        int pr = prec(p), k = p->t.k, c = p->t.c;
        if (!pr || pr < min) break;
        JN *b = nn(p, pr <= 3 ? E_LOG : E_BIN);
        b->op = (u8)(pr <= 3 ? pr : bin_op(k, c));
        next(p);
        b->a = l;
        b->b = binary(p, pr == 13 ? 13 : pr + 1);
        if (!b->b) return NULL;
        l = b;
    }
    return l;
}
static JN *assign(Ps *p)
{
    Tk *t = &p->t;
    DEEP(p);
    if (p->in_gen && t->k == K_ID && t->s == intern_c(p->rt, "yield")) {
        JN *y = nn(p, E_YIELD);
        next(p);
        if (!t->nl && !is_p(p, ')') && !is_p(p, ']') && !is_p(p, '}') && !is_p(p, ',') && !is_p(p, ';') && !is_p(p, ':') && t->k != K_EOF && !is_k(p, KW_in)) { if (eat(p, '*')) y->op = '*'; y->a = assign(p); if (!y->a) return NULL; }
        return y;
    }
    JN *l = binary(p, 1);
    if (!l) return NULL;
    if (is_p(p, '?')) {
        JN *c = nn(p, E_COND);
        int ni = p->no_in;
        next(p);
        p->no_in = 0;
        c->a = l; c->b = assign(p);
        p->no_in = ni;
        if (!c->b || !need(p, ':')) return NULL;
        c->c = assign(p);
        return c->c ? c : NULL;
    }
    if (t->k != K_PUN) return l;
    int op = 0;
    switch (t->c) {
    case '=': op = '='; break; case C2('+', '='): op = OP_ADD; break; case C2('-', '='): op = OP_SUB; break; case C2('*', '='): op = OP_MUL; break; case C2('/', '='): op = OP_DIV; break; case C2('%', '='): op = OP_MOD; break; case C3('*', '*', '='): op = OP_EXP; break;
    case C3('<', '<', '='): op = OP_SHL; break; case C3('>', '>', '='): op = OP_SHR; break; case C4('>', '>', '>', '='): op = OP_USHR; break; case C2('&', '='): op = OP_BAND; break; case C2('|', '='): op = OP_BOR; break; case C2('^', '='): op = OP_BXOR; break;
    case C3('&', '&', '='): op = 253; break; case C3('|', '|', '='): op = 254; break; case C3('?', '?', '='): op = 255; break;
    default: return l;
    }
    JN *a = nn(p, E_ASSIGN);
    a->op = (u8)op; a->fl = op != '=' ;
    if (op == '=') { if (!to_pattern(p, l, 0)) return NULL; } else if (l->t != E_ID && l->t != E_MEM && l->t != E_IDX) return fail(p, "Bad assignment target");
    next(p);
    a->a = l; a->b = assign(p);
    return a->b ? a : NULL;
}
static JN *expr(Ps *p)
{
    JN *e = assign(p);
    if (!e || !is_p(p, ',')) return e;
    JN *s = nn(p, E_SEQ), **at = &e->next;
    s->a = e;
    while (eat(p, ',')) { JN *n = assign(p); if (!n) return NULL; *at = n; at = &n->next; }
    return s;
}
static JN *binding(Ps *p)
{
    DEEP(p);
    if (p->t.k == K_ID) { JN *n = nn(p, E_ID); n->s = p->t.s; next(p); return n; }
    if (is_p(p, '[') || is_p(p, '{')) { JN *n = primary(p); return n && to_pattern(p, n, 1) ? n : NULL; }
    return fail(p, "Expected a name");
}
static JN *var_decl(Ps *p, int kind)                       /* the token after var, let or const */
{
    JN *v = nn(p, S_VAR), **at = &v->a;
    v->op = (u8)kind;
    do {
        JN *d = nn(p, S_DECL);
        d->a = binding(p);
        if (!d->a) return NULL;
        if (eat(p, '=')) { d->b = assign(p); if (!d->b) return NULL; }
        *at = d; at = &d->next;
    } while (eat(p, ','));
    return v;
}
static JN *block(Ps *p)
{
    JN *b = nn(p, S_BLOCK), **at = &b->a;
    if (!need(p, '{')) return NULL;
    while (!is_p(p, '}')) { if (p->t.k == K_EOF) return fail(p, "Unexpected end of the script"); JN *s = stmt(p); if (!s) return NULL; *at = s; at = &s->next; }
    next(p);
    return p->failed ? NULL : b;
}
static int let_ahead(Ps *p)                                /* "let" as a declaration */
{
    if (p->t.k != K_ID || p->t.s != intern_c(p->rt, "let")) return 0;
    int i = p->at;
    while (i < p->n && (white(p->s[i]) || nline(p->s[i]))) i++;
    if (i >= p->n) return 0;
    int c = p->s[i];
    if (c == '[' || c == '{') return 1;
    if (!id_start(c) && c != '\\') return 0;
    return !(c == 'i' && i + 2 < p->n && ((p->s[i + 1] == 'n' && !id_part(p->s[i + 2])))) ;
}
static JN *paren(Ps *p) { if (!need(p, '(')) return NULL; JN *e = expr(p); if (!e || !need(p, ')')) return NULL; return e; }
static JN *stmt(Ps *p)
{
    Tk *t = &p->t;
    JN *n;
    DEEP(p);
    if (t->k == K_PUN) {
        if (t->c == '{') return block(p);
        if (t->c == ';') { n = nn(p, S_EMPTY); next(p); return n; }
    }
    if (let_ahead(p)) { next(p); n = var_decl(p, VK_LET); if (n) semi(p); return p->failed ? NULL : n; }
    if (t->k == K_ID) {
        if (is_id(p, A_async)) {
            int i = p->at;
            while (i < p->n && white(p->s[i])) i++;
            static const char f[] = "function";
            int ok = i + 8 < p->n;
            for (int k = 0; k < 8 && ok; k++) ok = p->s[i + k] == f[k];
            if (ok && !id_part(p->s[i + 8])) { int p0 = t->p0; next(p); next(p); JN *q = function(p, FN_ASYNC); if (!q) return NULL; q->p0 = p0; n = nn(p, S_FUNC); n->a = q; n->s = q->s; return n; }
        }
        n = nn(p, S_EXPR);
        n->a = expr(p);
        if (!n->a) return NULL;
        if (n->a->t == E_ID && is_p(p, ':')) { JN *l = nn(p, S_LABEL); l->s = n->a->s; next(p); l->a = stmt(p); return l->a ? l : NULL; }
        semi(p);
        return p->failed ? NULL : n;
    }
    if (t->k == K_KEY && !t->esc) switch (t->c) {
    case KW_var: case KW_const: { int k = t->c == KW_var ? VK_VAR : VK_CONST; next(p); n = var_decl(p, k); if (n) semi(p); return p->failed ? NULL : n; }
    case KW_function: { int p0 = t->p0; next(p); JN *f = function(p, 0); if (!f) return NULL; f->p0 = p0; if (is_undef(f->s)) return fail(p, "A function needs a name"); n = nn(p, S_FUNC); n->a = f; n->s = f->s; return n; }
    case KW_class: return klass(p, 1);
    case KW_if: n = nn(p, S_IF); next(p); n->a = paren(p); if (!n->a) return NULL; n->b = stmt(p); if (!n->b) return NULL; if (is_k(p, KW_else)) { next(p); n->c = stmt(p); if (!n->c) return NULL; } return n;
    case KW_while: n = nn(p, S_WHILE); next(p); n->a = paren(p); if (!n->a) return NULL; n->b = stmt(p); return n->b ? n : NULL;
    case KW_do: n = nn(p, S_DO); next(p); n->b = stmt(p); if (!n->b) return NULL; if (!is_k(p, KW_while)) return fail(p, "Expected while"); next(p); n->a = paren(p); if (!n->a) return NULL; eat(p, ';'); return n;
    case KW_for: {
        n = nn(p, S_FOR);
        next(p);
        int aw = 0;
        if (t->k == K_ID && t->s == intern_c(p->rt, "await")) { aw = 1; next(p); }
        if (!need(p, '(')) return NULL;
        JN *init = NULL;
        p->no_in = 1;
        if (is_p(p, ';')) {}
        else if (is_k(p, KW_var) || is_k(p, KW_const) || let_ahead(p)) { int k = t->k == K_ID ? VK_LET : t->c == KW_var ? VK_VAR : VK_CONST; next(p); init = var_decl(p, k); if (!init) return NULL; }
        else { init = expr(p); if (!init) return NULL; }
        p->no_in = 0;
        if (init && (is_k(p, KW_in) || is_id(p, A_of))) {
            int of = !is_k(p, KW_in);
            n->t = of ? S_FOROF : S_FORIN;
            n->op = (u8)aw;
            if (init->t != S_VAR && !to_pattern(p, init, 0)) return NULL;
            if (init->t == S_VAR && init->a->next) return fail(p, "Too many variables in for");
            next(p);
            n->a = init; n->b = of ? assign(p) : expr(p);
            if (!n->b || !need(p, ')')) return NULL;
            n->d = stmt(p);
            return n->d ? n : NULL;
        }
        if (!need(p, ';')) return NULL;
        n->a = init;
        if (!is_p(p, ';')) { n->b = expr(p); if (!n->b) return NULL; }
        if (!need(p, ';')) return NULL;
        if (!is_p(p, ')')) { n->c = expr(p); if (!n->c) return NULL; }
        if (!need(p, ')')) return NULL;
        n->d = stmt(p);
        return n->d ? n : NULL;
    }
    case KW_return: if (!p->in_fn) return fail(p, "return outside of a function"); n = nn(p, S_RETURN); next(p); if (!t->nl && !is_p(p, ';') && !is_p(p, '}') && t->k != K_EOF) { n->a = expr(p); if (!n->a) return NULL; } semi(p); return p->failed ? NULL : n;
    case KW_break: case KW_continue: n = nn(p, t->c == KW_break ? S_BREAK : S_CONTINUE); next(p); if (t->k == K_ID && !t->nl) { n->s = t->s; next(p); } semi(p); return p->failed ? NULL : n;
    case KW_throw: n = nn(p, S_THROW); next(p); if (t->nl) return fail(p, "Line break after throw"); n->a = expr(p); if (!n->a) return NULL; semi(p); return p->failed ? NULL : n;
    case KW_try:
        n = nn(p, S_TRY); next(p);
        n->a = block(p);
        if (!n->a) return NULL;
        if (is_k(p, KW_catch)) { next(p); if (eat(p, '(')) { n->d = binding(p); if (!n->d || !need(p, ')')) return NULL; } n->b = block(p); if (!n->b) return NULL; }
        if (is_k(p, KW_finally)) { next(p); n->c = block(p); if (!n->c) return NULL; }
        if (!n->b && !n->c) return fail(p, "try without catch or finally");
        return n;
    case KW_switch: {
        n = nn(p, S_SWITCH); next(p);
        n->a = paren(p);
        if (!n->a || !need(p, '{')) return NULL;
        JN **at = &n->b;
        while (!is_p(p, '}')) {
            JN *c = nn(p, S_CASE), **sa = &c->b;
            if (is_k(p, KW_case)) { next(p); c->a = expr(p); if (!c->a) return NULL; } else if (is_k(p, KW_default)) { next(p); c->op = 1; } else return fail(p, "Expected case");
            if (!need(p, ':')) return NULL;
            while (!is_p(p, '}') && !is_k(p, KW_case) && !is_k(p, KW_default)) { if (t->k == K_EOF) return fail(p, "Unexpected end of the script"); JN *s = stmt(p); if (!s) return NULL; *sa = s; sa = &s->next; }
            *at = c; at = &c->next;
        }
        next(p);
        return n;
    }
    case KW_debugger: n = nn(p, S_EMPTY); next(p); semi(p); return n;
    case KW_import: case KW_export: return fail(p, "Modules are not supported");
    case KW_with: return fail(p, "with is not supported");
    }
    n = nn(p, S_EXPR);
    n->a = expr(p);
    if (!n->a) return NULL;
    semi(p);
    return p->failed ? NULL : n;
}
JN *js_parse(RT *rt, Arena *a, const u16 *s, int n, int line, int as_function)
{
    Ps p;
    memset(&p, 0, sizeof p);
    p.rt = rt; p.a = a; p.s = s; p.n = n; p.line = line;
    if (n > 2 && s[0] == '#' && s[1] == '!') while (p.at < n && !nline(s[p.at])) p.at++;
    next(&p);
    JN *f = nn(&p, E_FUNC), **at = &f->b;
    f->fl = FN_SIMPLE;
    int dir = 1;
    if (as_function) {                                     /* the text is one function expression */
        JN *e = assign(&p), *x = nn(&p, S_EXPR);
        if (!e || p.failed) return NULL;
        if (p.t.k != K_EOF) return fail(&p, "Unexpected token");
        x->a = e; f->b = x;
        return f;
    }
    while (p.t.k != K_EOF && !p.failed) {
        JN *q = stmt(&p);
        if (!q) return NULL;
        if (dir && q->t == S_EXPR && q->a->t == E_STR) { if (directive(&p, q)) { p.strict = 1; f->fl |= FN_STRICT; } } else dir = 0;
        *at = q; at = &q->next;
    }
    f->p1 = n;
    return p.failed ? NULL : f;
}
