/*
 * glsl_pp.c - the GLSL preprocessor and lexer: comments, line
 * continuations, #version/#define (object and function-like, ##)/#undef/
 * #if/#ifdef/#ifndef/#elif/#else/#endif/#line/#error/#extension/#pragma,
 * __LINE__ / __VERSION__, then tokens for the parser. Also the compiler's
 * arena allocator and its info log.
 */
#include "glsl_int.h"
#include <stdarg.h>

/* ==== arena ============================================================== */
void *ar_alloc(arena *a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->used + n > a->head->size) {
        size_t sz = n > 65536 ? n : 65536;
        arena_blk *b = malloc(sizeof *b + sz);
        if (!b) abort();
        b->next = a->head; b->used = 0; b->size = sz;
        a->head = b;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    memset(p, 0, n);
    return p;
}
char *ar_strdup(arena *a, const char *s)
{
    size_t n = strlen(s);
    char *d = ar_alloc(a, n + 1);
    memcpy(d, s, n);
    return d;
}
void ar_free(arena *a)
{
    for (arena_blk *b = a->head, *n; b; b = n) { n = b->next; free(b); }
    a->head = NULL;
}

/* ==== log ================================================================ */
static void log_add(glsl_shader *s, const char *t)
{
    size_t n = strlen(t);
    if (s->loglen + n + 1 > s->logcap) {
        s->logcap = (s->loglen + n + 1) * 2 + 256;
        s->log = realloc(s->log, s->logcap);
    }
    memcpy(s->log + s->loglen, t, n + 1);
    s->loglen += n;
}
void gl_log(glsl_shader *s, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_add(s, buf);
}
void gl_error(glsl_shader *s, int line, const char *fmt, ...)
{
    char buf[400], out[480];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pgl_snprintf(out, sizeof out, "ERROR: 0:%d: %s\n", line, buf);
    log_add(s, out);
    s->errors++;
    longjmp(s->fail, 1);
}
void gl_warn(glsl_shader *s, int line, const char *fmt, ...)
{
    char buf[400], out[480];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pgl_snprintf(out, sizeof out, "WARNING: 0:%d: %s\n", line, buf);
    log_add(s, out);
}

/* ==== token arrays ======================================================= */
typedef struct { tok *t; int n, cap; } tvec;
static void tv_push(tvec *v, const tok *t)
{
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 64; v->t = realloc(v->t, sizeof(tok) * (size_t)v->cap); }
    v->t[v->n++] = *t;
}

static int is_id0(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_dig(int c) { return c >= '0' && c <= '9'; }
static int is_id(int c) { return is_id0(c) || is_dig(c); }

/* parse a float literal (decimal, exponent) without the C library */
static double parse_float(const char *p)
{
    double v = 0, scale = 1;
    int exp = 0, esign = 1;
    while (is_dig(*p)) v = v * 10 + (*p++ - '0');
    if (*p == '.') { p++; while (is_dig(*p)) { v = v * 10 + (*p++ - '0'); scale *= 10; } }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '-') { esign = -1; p++; } else if (*p == '+') p++;
        while (is_dig(*p)) exp = exp * 10 + (*p++ - '0');
    }
    v /= scale;
    double m = 1;
    for (int i = 0; i < exp && i < 400; i++) m *= 10;
    return esign > 0 ? v * m : v / m;
}

/* tokenize one logical line; returns 0 on a bad character */
static int lex_line(glsl_shader *s, const char *p, int line, tvec *out)
{
    static const struct { const char *t; int op; } ops[] = {
        { "<<=", TP_SHLEQ }, { ">>=", TP_SHREQ }, { "++", TP_INC }, { "--", TP_DEC }, { "+=", TP_ADDEQ },
        { "-=", TP_SUBEQ }, { "*=", TP_MULEQ }, { "/=", TP_DIVEQ }, { "%=", TP_MODEQ }, { "&=", TP_ANDEQ },
        { "|=", TP_OREQ }, { "^=", TP_XOREQ }, { "&&", TP_ANDAND }, { "||", TP_OROR }, { "^^", TP_XORXOR },
        { "==", TP_EQ }, { "!=", TP_NE }, { "<=", TP_LE }, { ">=", TP_GE }, { "<<", TP_SHL }, { ">>", TP_SHR },
        { "##", TP_HASHHASH },
    };
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\f' || *p == '\v') { p++; continue; }
        tok t;
        memset(&t, 0, sizeof t);
        t.line = line;
        if (is_id0(*p)) {
            const char *b = p;
            while (is_id(*p)) p++;
            char *id = ar_alloc(&s->ar, (size_t)(p - b) + 1);
            memcpy(id, b, (size_t)(p - b));
            t.kind = TK_IDENT; t.s = id;
            tv_push(out, &t);
            continue;
        }
        if (is_dig(*p) || (*p == '.' && is_dig(p[1]))) {
            const char *b = p;
            int isf = 0;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                u64 v = 0;
                while (is_dig(*p) || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))
                    { int c = *p++; v = v * 16 + (u64)(is_dig(c) ? c - '0' : (c | 32) - 'a' + 10); }
                t.kind = TK_INT; t.ival = (s64)(u32)v;
            } else {
                while (is_dig(*p)) p++;
                if (*p == '.') { isf = 1; p++; while (is_dig(*p)) p++; }
                if (*p == 'e' || *p == 'E') {
                    isf = 1; p++;
                    if (*p == '+' || *p == '-') p++;
                    while (is_dig(*p)) p++;
                }
                if (isf) { t.kind = TK_FLOAT; t.fval = parse_float(b); }
                else if (*b == '0' && p - b > 1) {           /* octal */
                    u64 v = 0;
                    for (const char *q = b; q < p; q++) v = v * 8 + (u64)(*q - '0');
                    t.kind = TK_INT; t.ival = (s64)(u32)v;
                } else {
                    u64 v = 0;
                    for (const char *q = b; q < p; q++) v = v * 10 + (u64)(*q - '0');
                    t.kind = TK_INT; t.ival = (s64)(u32)v;
                }
            }
            if (t.kind == TK_INT && (*p == 'u' || *p == 'U')) { p++; t.kind = TK_UINT; }
            else if (*p == 'f' || *p == 'F') { p++; if (t.kind == TK_INT) { t.kind = TK_FLOAT; t.fval = (double)t.ival; } }
            else if ((*p == 'l' && p[1] == 'f') || (*p == 'L' && p[1] == 'F')) { p += 2; t.kind = TK_FLOAT; }
            if (t.kind == TK_INT && t.ival >= 0x80000000ll) t.ival -= 0x100000000ll;   /* wraps like int */
            size_t n = (size_t)(p - b);
            t.s = ar_alloc(&s->ar, n + 1);
            memcpy(t.s, b, n);
            tv_push(out, &t);
            continue;
        }
        int found = 0;
        for (size_t i = 0; i < PGL_COUNT(ops); i++) {
            size_t n = strlen(ops[i].t);
            if (!strncmp(p, ops[i].t, n)) { t.kind = TK_PUNCT; t.op = ops[i].op; p += n; found = 1; break; }
        }
        if (!found) {
            if (!strchr("+-*/%<>=!~&|^?:;,.()[]{}#", *p)) {
                char m[8];
                pgl_snprintf(m, sizeof m, "%c", *p);
                gl_error(s, line, "unexpected character '%s'", m);
            }
            t.kind = TK_PUNCT; t.op = *p++;
        }
        tv_push(out, &t);
    }
    return 1;
}

/* ==== macros ============================================================= */
typedef struct macro {
    struct macro *next;
    char *name;
    int nparams;          /* -1: object-like */
    char **params;
    tok *body; int nbody;
    int disabled;
} macro;

typedef struct pp {
    glsl_shader *s;
    macro *macros;
    int line_delta;
    int cur_line;
} pp;

static macro *find_macro(pp *P, const char *name)
{
    for (macro *m = P->macros; m; m = m->next) if (!strcmp(m->name, name)) return m;
    return NULL;
}

static void expand(pp *P, const tok *in, int n, tvec *out, int line);

static tok mk_int_tok(pp *P, s64 v, int line)
{
    tok t;
    memset(&t, 0, sizeof t);
    t.kind = TK_INT; t.ival = v; t.line = line;
    char b[24];
    pgl_snprintf(b, sizeof b, "%lld", (long long)v);
    t.s = ar_strdup(&P->s->ar, b);
    return t;
}

/* expand macros in in[0..n) into out */
static void expand(pp *P, const tok *in, int n, tvec *out, int line)
{
    for (int i = 0; i < n; i++) {
        tok t = in[i];
        t.line = line;
        if (t.kind != TK_IDENT) { tv_push(out, &t); continue; }
        if (!strcmp(t.s, "__LINE__")) { tok x = mk_int_tok(P, line, line); tv_push(out, &x); continue; }
        if (!strcmp(t.s, "__FILE__")) { tok x = mk_int_tok(P, 0, line); tv_push(out, &x); continue; }
        if (!strcmp(t.s, "__VERSION__")) { tok x = mk_int_tok(P, P->s->version, line); tv_push(out, &x); continue; }
        macro *m = find_macro(P, t.s);
        if (!m || m->disabled) { tv_push(out, &t); continue; }
        if (m->nparams < 0) {
            m->disabled = 1;
            expand(P, m->body, m->nbody, out, line);
            m->disabled = 0;
            continue;
        }
        if (i + 1 >= n || in[i + 1].kind != TK_PUNCT || in[i + 1].op != '(') { tv_push(out, &t); continue; }
        /* collect the arguments */
        int j = i + 2, depth = 0, na = 0;
        int astart[32], aend[32];
        astart[0] = j;
        for (; j < n; j++) {
            if (in[j].kind == TK_PUNCT && in[j].op == '(') depth++;
            else if (in[j].kind == TK_PUNCT && in[j].op == ')') {
                if (depth == 0) break;
                depth--;
            } else if (in[j].kind == TK_PUNCT && in[j].op == ',' && depth == 0) {
                if (na < 31) { aend[na] = j; na++; astart[na] = j + 1; }
            }
        }
        if (j >= n) gl_error(P->s, line, "unterminated call of macro %s", m->name);
        aend[na] = j;
        int nargs = (astart[0] == j && na == 0) ? 0 : na + 1;
        if (nargs != m->nparams && !(m->nparams == 0 && nargs == 0))
            gl_error(P->s, line, "macro %s expects %d arguments, %d given", m->name, m->nparams, nargs);
        /* substitute (arguments pre-expanded) */
        tvec body = { 0 };
        for (int k = 0; k < m->nbody; k++) {
            const tok *bt = &m->body[k];
            int pi = -1;
            if (bt->kind == TK_IDENT)
                for (int q = 0; q < m->nparams; q++) if (!strcmp(m->params[q], bt->s)) { pi = q; break; }
            int paste = (k + 1 < m->nbody && m->body[k + 1].kind == TK_PUNCT && m->body[k + 1].op == TP_HASHHASH) ||
                        (k > 0 && m->body[k - 1].kind == TK_PUNCT && m->body[k - 1].op == TP_HASHHASH);
            if (pi >= 0) {
                if (paste) for (int q = astart[pi]; q < aend[pi]; q++) tv_push(&body, &in[q]);
                else expand(P, in + astart[pi], aend[pi] - astart[pi], &body, line);
            } else tv_push(&body, bt);
        }
        /* token pasting */
        tvec pasted = { 0 };
        for (int k = 0; k < body.n; k++) {
            if (body.t[k].kind == TK_PUNCT && body.t[k].op == TP_HASHHASH && pasted.n > 0 && k + 1 < body.n) {
                tok *a = &pasted.t[pasted.n - 1], *b = &body.t[k + 1];
                const char *as = a->s ? a->s : "", *bs = b->s ? b->s : "";
                char *ns = ar_alloc(&P->s->ar, strlen(as) + strlen(bs) + 1);
                strcpy(ns, as); strcat(ns, bs);
                tvec re = { 0 };
                lex_line(P->s, ns, line, &re);
                pasted.n--;
                for (int q = 0; q < re.n; q++) tv_push(&pasted, &re.t[q]);
                free(re.t);
                k++;
                continue;
            }
            tv_push(&pasted, &body.t[k]);
        }
        free(body.t);
        m->disabled = 1;
        expand(P, pasted.t, pasted.n, out, line);
        m->disabled = 0;
        free(pasted.t);
        i = j;
    }
}

/* ==== #if expressions ==================================================== */
typedef struct { const tok *t; int n, i; pp *P; int line; } cexpr;
static s64 ce_cond(cexpr *c);
static int ce_is(cexpr *c, int op) { return c->i < c->n && c->t[c->i].kind == TK_PUNCT && c->t[c->i].op == op; }
static s64 ce_primary(cexpr *c)
{
    if (c->i >= c->n) gl_error(c->P->s, c->line, "syntax error in #if");
    const tok *t = &c->t[c->i++];
    if (t->kind == TK_INT || t->kind == TK_UINT) return t->ival;
    if (t->kind == TK_IDENT) return 0;                 /* undefined macro */
    if (t->kind == TK_PUNCT) {
        if (t->op == '(') { s64 v = ce_cond(c); if (!ce_is(c, ')')) gl_error(c->P->s, c->line, "missing ) in #if"); c->i++; return v; }
        if (t->op == '!') return !ce_primary(c);
        if (t->op == '~') return ~ce_primary(c);
        if (t->op == '-') return -ce_primary(c);
        if (t->op == '+') return ce_primary(c);
    }
    gl_error(c->P->s, c->line, "syntax error in #if");
}
static int ce_prec(int op)
{
    switch (op) {
    case '*': case '/': case '%': return 10;
    case '+': case '-': return 9;
    case TP_SHL: case TP_SHR: return 8;
    case '<': case '>': case TP_LE: case TP_GE: return 7;
    case TP_EQ: case TP_NE: return 6;
    case '&': return 5;
    case '^': return 4;
    case '|': return 3;
    case TP_ANDAND: return 2;
    case TP_OROR: return 1;
    }
    return 0;
}
static s64 ce_bin(cexpr *c, int minp)
{
    s64 l = ce_primary(c);
    for (;;) {
        if (c->i >= c->n || c->t[c->i].kind != TK_PUNCT) return l;
        int op = c->t[c->i].op, p = ce_prec(op);
        if (!p || p < minp) return l;
        c->i++;
        s64 r = ce_bin(c, p + 1);
        switch (op) {
        case '*': l *= r; break;
        case '/': if (!r) gl_error(c->P->s, c->line, "division by zero in #if"); l /= r; break;
        case '%': if (!r) gl_error(c->P->s, c->line, "division by zero in #if"); l %= r; break;
        case '+': l += r; break;
        case '-': l -= r; break;
        case TP_SHL: l <<= r; break;
        case TP_SHR: l >>= r; break;
        case '<': l = l < r; break;
        case '>': l = l > r; break;
        case TP_LE: l = l <= r; break;
        case TP_GE: l = l >= r; break;
        case TP_EQ: l = l == r; break;
        case TP_NE: l = l != r; break;
        case '&': l &= r; break;
        case '^': l ^= r; break;
        case '|': l |= r; break;
        case TP_ANDAND: l = l && r; break;
        case TP_OROR: l = l || r; break;
        }
    }
}
static s64 ce_cond(cexpr *c)
{
    s64 v = ce_bin(c, 1);
    if (ce_is(c, '?')) {
        c->i++;
        s64 a = ce_cond(c);
        if (!ce_is(c, ':')) gl_error(c->P->s, c->line, "missing : in #if");
        c->i++;
        s64 b = ce_cond(c);
        return v ? a : b;
    }
    return v;
}

static s64 eval_if(pp *P, tok *t, int n, int line)
{
    /* defined X / defined(X) first, then macro expansion */
    tvec pre = { 0 };
    for (int i = 0; i < n; i++) {
        if (t[i].kind == TK_IDENT && !strcmp(t[i].s, "defined")) {
            int paren = i + 1 < n && t[i + 1].kind == TK_PUNCT && t[i + 1].op == '(';
            int k = i + 1 + paren;
            if (k >= n || t[k].kind != TK_IDENT) gl_error(P->s, line, "defined needs a name");
            const char *nm = t[k].s;
            int def = find_macro(P, nm) || !strcmp(nm, "__LINE__") || !strcmp(nm, "__FILE__") || !strcmp(nm, "__VERSION__");
            tok x = mk_int_tok(P, def, line);
            tv_push(&pre, &x);
            i = k + paren;
            continue;
        }
        tv_push(&pre, &t[i]);
    }
    tvec ex = { 0 };
    expand(P, pre.t, pre.n, &ex, line);
    cexpr c = { ex.t, ex.n, 0, P, line };
    s64 v = ce_cond(&c);
    if (c.i != c.n) gl_error(P->s, line, "syntax error in #if");
    free(pre.t); free(ex.t);
    return v;
}

/* ==== the preprocessor =================================================== */
static void define(pp *P, const char *name, const char *body)
{
    macro *m = ar_alloc(&P->s->ar, sizeof *m);
    m->name = ar_strdup(&P->s->ar, name);
    m->nparams = -1;
    tvec v = { 0 };
    lex_line(P->s, body, 0, &v);
    m->body = ar_alloc(&P->s->ar, sizeof(tok) * (size_t)(v.n + 1));
    memcpy(m->body, v.t, sizeof(tok) * (size_t)v.n);
    m->nbody = v.n;
    free(v.t);
    m->next = P->macros; P->macros = m;
}

int pp_run(glsl_shader *s, const char *src)
{
    pp P;
    memset(&P, 0, sizeof P);
    P.s = s;
    /* 1. comments out (newlines kept), continuation lines joined */
    size_t n = strlen(src);
    char *buf = malloc(n + 2);
    int *line_of = malloc(sizeof(int) * (n + 2));
    size_t o = 0;
    int line = 1;
    for (size_t i = 0; i < n;) {
        if (src[i] == '/' && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') {
                if (src[i] == '\\' && (src[i + 1] == '\n' || (src[i + 1] == '\r' && src[i + 2] == '\n'))) { i += src[i + 1] == '\r' ? 3 : 2; line++; continue; }
                i++;
            }
            continue;
        }
        if (src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i < n && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') { line_of[o] = line; buf[o++] = '\n'; line++; }
                i++;
            }
            i += 2;
            line_of[o] = line; buf[o++] = ' ';
            continue;
        }
        if (src[i] == '\\' && (src[i + 1] == '\n' || (src[i + 1] == '\r' && src[i + 2] == '\n'))) {
            i += src[i + 1] == '\r' ? 3 : 2; line++;
            continue;
        }
        line_of[o] = line;
        if (src[i] == '\n') line++;
        buf[o++] = src[i++];
    }
    buf[o] = 0;
    line_of[o] = line;

    /* 2. lines */
    tvec out = { 0 };
    int stack[64], sp = 0;           /* per #if level: bit0 = active now, bit1 = a branch was taken, bit2 = parent active */
    int active = 1, first_line = 1;
    s->version = 110;
    char *p = buf;
    int ok = 1;
    while (*p) {
        char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        int ln = line_of[p - buf] + P.line_delta;
        char save = p[len];
        p[len] = 0;
        char *q = p;
        while (*q == ' ' || *q == '\t' || *q == '\r') q++;
        if (*q == '#') {
            q++;
            while (*q == ' ' || *q == '\t') q++;
            tvec dt = { 0 };
            lex_line(s, q, ln, &dt);
            const char *d = dt.n && dt.t[0].kind == TK_IDENT ? dt.t[0].s : "";
            if (!strcmp(d, "if") || !strcmp(d, "ifdef") || !strcmp(d, "ifndef")) {
                if (sp >= 63) gl_error(s, ln, "#if nesting too deep");
                int v = 0;
                if (active) {
                    if (!strcmp(d, "if")) v = eval_if(&P, dt.t + 1, dt.n - 1, ln) != 0;
                    else {
                        if (dt.n < 2 || dt.t[1].kind != TK_IDENT) gl_error(s, ln, "#%s needs a name", d);
                        v = find_macro(&P, dt.t[1].s) != NULL;
                        if (!strcmp(dt.t[1].s, "GL_ES")) v = 0;
                        if (d[2] == 'n') v = !v;
                    }
                }
                stack[sp++] = (active ? 4 : 0) | (v ? 3 : 0);
                active = active && v;
            } else if (!strcmp(d, "elif")) {
                if (!sp) gl_error(s, ln, "#elif without #if");
                int st = stack[sp - 1];
                int v = 0;
                if ((st & 4) && !(st & 2)) v = eval_if(&P, dt.t + 1, dt.n - 1, ln) != 0;
                stack[sp - 1] = (st & 6) | (v ? 3 : 0);
                active = v;
            } else if (!strcmp(d, "else")) {
                if (!sp) gl_error(s, ln, "#else without #if");
                int st = stack[sp - 1];
                int v = (st & 4) && !(st & 2);
                stack[sp - 1] = (st & 6) | (v ? 3 : 0);
                active = v;
            } else if (!strcmp(d, "endif")) {
                if (!sp) gl_error(s, ln, "#endif without #if");
                sp--;
                active = (stack[sp] & 4) != 0;
            } else if (!active) {
                /* skipped */
            } else if (!strcmp(d, "version")) {
                if (!first_line) gl_error(s, ln, "#version must come first");
                if (dt.n < 2 || dt.t[1].kind != TK_INT) gl_error(s, ln, "bad #version");
                s->version = (int)dt.t[1].ival;
                if (dt.n > 2 && dt.t[2].kind == TK_IDENT) {
                    if (!strcmp(dt.t[2].s, "core")) s->core = 1;
                    else if (!strcmp(dt.t[2].s, "es")) s->es = 1;
                }
                if (s->version != 100 && s->version != 110 && s->version != 120 && s->version != 130 && s->version != 140 &&
                    s->version != 150 && s->version != 300 && s->version != 330 && s->version != 400 && s->version != 410 &&
                    s->version != 420 && s->version != 430 && s->version != 440 && s->version != 450 && s->version != 460)
                    gl_error(s, ln, "GLSL version %d is not supported", s->version);
                if (s->version == 100 || s->version == 300) s->es = 1;
                if (s->version >= 150 && s->version != 300 && !s->core && !(dt.n > 2)) s->core = 1;   /* default profile is core */
                if (s->core) define(&P, "GL_core_profile", "1");
                else if (s->version >= 150) define(&P, "GL_compatibility_profile", "1");
                if (s->es) define(&P, "GL_ES", "1");
            } else if (!strcmp(d, "define")) {
                if (dt.n < 2 || dt.t[1].kind != TK_IDENT) gl_error(s, ln, "#define needs a name");
                macro *m = ar_alloc(&s->ar, sizeof *m);
                m->name = dt.t[1].s;
                m->nparams = -1;
                int bi = 2;
                /* function-like only if '(' follows the name immediately */
                const char *after = strstr(q, m->name) + strlen(m->name);
                if (*after == '(') {
                    m->nparams = 0;
                    m->params = ar_alloc(&s->ar, sizeof(char *) * 32);
                    bi = 3;
                    while (bi < dt.n && !(dt.t[bi].kind == TK_PUNCT && dt.t[bi].op == ')')) {
                        if (dt.t[bi].kind == TK_IDENT && m->nparams < 32) m->params[m->nparams++] = dt.t[bi].s;
                        bi++;
                    }
                    bi++;
                }
                m->nbody = dt.n > bi ? dt.n - bi : 0;
                m->body = ar_alloc(&s->ar, sizeof(tok) * (size_t)(m->nbody + 1));
                if (m->nbody) memcpy(m->body, dt.t + bi, sizeof(tok) * (size_t)m->nbody);
                if (!strncmp(m->name, "GL_", 3) && !s->in_prelude) gl_error(s, ln, "names beginning with GL_ are reserved");
                m->next = P.macros; P.macros = m;
            } else if (!strcmp(d, "undef")) {
                if (dt.n >= 2 && dt.t[1].kind == TK_IDENT)
                    for (macro **pm = &P.macros; *pm; pm = &(*pm)->next) if (!strcmp((*pm)->name, dt.t[1].s)) { *pm = (*pm)->next; break; }
            } else if (!strcmp(d, "line")) {
                if (dt.n >= 2 && dt.t[1].kind == TK_INT) P.line_delta += (int)dt.t[1].ival - (ln + 1);
            } else if (!strcmp(d, "error")) {
                gl_error(s, ln, "#error %s", q + 5);
            } else if (!strcmp(d, "extension") || !strcmp(d, "pragma") || !dt.n) {
                /* ignored: every extension we support is always on */
            } else gl_error(s, ln, "unknown directive #%s", d);
            free(dt.t);
            if (dt.n) first_line = 0;
        } else if (active) {
            tvec lt = { 0 };
            lex_line(s, p, ln, &lt);
            if (lt.n) first_line = 0;
            expand(&P, lt.t, lt.n, &out, ln);
            free(lt.t);
        }
        p[len] = save;
        p += len + (e ? 1 : 0);
    }
    if (sp) { free(buf); free(line_of); gl_error(s, line, "missing #endif"); }
    tok eof;
    memset(&eof, 0, sizeof eof);
    eof.kind = TK_EOF; eof.line = line;
    tv_push(&out, &eof);
    s->toks = ar_alloc(&s->ar, sizeof(tok) * (size_t)out.n);
    memcpy(s->toks, out.t, sizeof(tok) * (size_t)out.n);
    s->ntoks = out.n;
    s->pos = 0;
    free(out.t);
    free(buf);
    free(line_of);
    return ok;
}
