/*
 * glsl_parse.c - the GLSL parser and type checker: declarations (qualifiers,
 * layout, structs, arrays), functions with overloads, statements, expressions
 * with the vector/matrix rules, constructors, swizzles, built-in functions,
 * constant folding. Produces a typed AST per function (glsl_int.h).
 */
#include "glsl_int.h"

/* ==== types ============================================================== */
int ty_equal(const type *a, const type *b)
{
    return a->base == b->base && a->rows == b->rows && a->cols == b->cols && a->arr == b->arr && a->st == b->st &&
           (a->base != B_SAMPLER || a->samp == b->samp);
}
int ty_comps(const type *t) { return t->rows * t->cols; }
int ty_regs(const type *t)
{
    int n;
    if (t->base == B_STRUCT) { n = 0; for (int i = 0; i < t->st->nf; i++) n += ty_regs(&t->st->f[i].ty); }
    else n = t->cols;
    return n * (t->arr > 0 ? t->arr : 1);
}
int ty_is_scalar(const type *t) { return !t->arr && t->base >= B_FLOAT && t->base <= B_BOOL && t->rows == 1 && t->cols == 1; }
int ty_is_vector(const type *t) { return !t->arr && t->base >= B_FLOAT && t->base <= B_BOOL && t->rows > 1 && t->cols == 1; }
int ty_is_matrix(const type *t) { return !t->arr && t->base == B_FLOAT && t->cols > 1; }
int ty_is_numeric(const type *t) { return !t->arr && t->base >= B_FLOAT && t->base <= B_UINT; }
type ty_elem(const type *t)
{
    type e = *t;
    if (t->arr) { e.arr = 0; return e; }
    if (t->cols > 1) { e.cols = 1; return e; }
    e.rows = 1;
    return e;
}
void ty_name(const type *t, char *buf, int n)
{
    char b[64];
    if (t->base == B_STRUCT) pgl_snprintf(b, sizeof b, "%s", t->st->name);
    else if (t->base == B_VOID) pgl_snprintf(b, sizeof b, "void");
    else if (t->base == B_SAMPLER) pgl_snprintf(b, sizeof b, "sampler");
    else if (t->cols > 1) { if (t->cols == t->rows) pgl_snprintf(b, sizeof b, "mat%d", t->cols); else pgl_snprintf(b, sizeof b, "mat%dx%d", t->cols, t->rows); }
    else if (t->rows > 1) pgl_snprintf(b, sizeof b, "%svec%d", t->base == B_INT ? "i" : t->base == B_UINT ? "u" : t->base == B_BOOL ? "b" : "", t->rows);
    else pgl_snprintf(b, sizeof b, "%s", t->base == B_INT ? "int" : t->base == B_UINT ? "uint" : t->base == B_BOOL ? "bool" : "float");
    if (t->arr) pgl_snprintf(buf, (size_t)n, "%s[%d]", b, t->arr); else pgl_snprintf(buf, (size_t)n, "%s", b);
}
u32 ty_gl(const type *t)
{
    if (t->base == B_SAMPLER) {
        int sh = t->samp & PGL_TEX_SHADOW;
        switch (t->samp & 15) {
        case PGL_TEX_1D: return sh ? GL_SAMPLER_1D_SHADOW : GL_SAMPLER_1D;
        case PGL_TEX_3D: return GL_SAMPLER_3D;
        case PGL_TEX_CUBE: return sh ? GL_SAMPLER_CUBE_SHADOW : GL_SAMPLER_CUBE;
        case PGL_TEX_RECT: return GL_SAMPLER_2D_RECT;
        default: return sh ? GL_SAMPLER_2D_SHADOW : GL_SAMPLER_2D;
        }
    }
    if (t->cols > 1) {
        static const u32 m[3][3] = { { GL_FLOAT_MAT2, GL_FLOAT_MAT2x3, GL_FLOAT_MAT2x4 }, { GL_FLOAT_MAT3x2, GL_FLOAT_MAT3, GL_FLOAT_MAT3x4 },
                                     { GL_FLOAT_MAT4x2, GL_FLOAT_MAT4x3, GL_FLOAT_MAT4 } };
        return m[t->cols - 2][t->rows - 2];
    }
    static const u32 v[4][4] = { { GL_FLOAT, GL_FLOAT_VEC2, GL_FLOAT_VEC3, GL_FLOAT_VEC4 }, { GL_INT, GL_INT_VEC2, GL_INT_VEC3, GL_INT_VEC4 },
                                 { GL_UNSIGNED_INT, GL_UNSIGNED_INT_VEC2, GL_UNSIGNED_INT_VEC3, GL_UNSIGNED_INT_VEC4 },
                                 { GL_BOOL, GL_BOOL_VEC2, GL_BOOL_VEC3, GL_BOOL_VEC4 } };
    if (t->base < B_FLOAT || t->base > B_BOOL) return GL_FLOAT;
    return v[t->base - B_FLOAT][t->rows - 1];
}

/* ==== token helpers ====================================================== */
#define TOK(s) (&(s)->toks[(s)->pos])
static int at_p(glsl_shader *s, int op) { return TOK(s)->kind == TK_PUNCT && TOK(s)->op == op; }
static int at_id(glsl_shader *s, const char *id) { return TOK(s)->kind == TK_IDENT && !strcmp(TOK(s)->s, id); }
static int accept_p(glsl_shader *s, int op) { if (at_p(s, op)) { s->pos++; return 1; } return 0; }
static int accept_id(glsl_shader *s, const char *id) { if (at_id(s, id)) { s->pos++; return 1; } return 0; }
static const char *tok_text(const tok *t)
{
    static char b[8];
    if (t->kind == TK_EOF) return "end of file";
    if (t->s) return t->s;
    if (t->op < 256) { b[0] = (char)t->op; b[1] = 0; return b; }
    static const char *names[] = { "++", "--", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "|=", "^=", "&&", "||", "^^", "==", "!=", "<=", ">=", "<<", ">>", "##" };
    return names[t->op - 256];
}
static void expect_p(glsl_shader *s, int op)
{
    if (!accept_p(s, op)) {
        char e[8] = { (char)op, 0 };
        gl_error(s, TOK(s)->line, "syntax error: expected '%s' before '%s'", e, tok_text(TOK(s)));
    }
}
static char *expect_ident(glsl_shader *s)
{
    if (TOK(s)->kind != TK_IDENT) gl_error(s, TOK(s)->line, "syntax error: expected a name before '%s'", tok_text(TOK(s)));
    return s->toks[s->pos++].s;
}

/* ==== scopes ============================================================= */
static scope *scope_push(glsl_shader *s)
{
    scope *sc = ar_alloc(&s->ar, sizeof *sc);
    sc->up = s->cur; s->cur = sc;
    return sc;
}
static void scope_pop(glsl_shader *s) { s->cur = s->cur->up; }
static sym *sym_find(glsl_shader *s, const char *name)
{
    for (scope *sc = s->cur; sc; sc = sc->up)
        for (int i = sc->n - 1; i >= 0; i--) if (!strcmp(sc->syms[i]->name, name)) return sc->syms[i];
    return NULL;
}
static sdef *struct_find(glsl_shader *s, const char *name)
{
    for (scope *sc = s->cur; sc; sc = sc->up)
        for (int i = sc->ns - 1; i >= 0; i--) if (!strcmp(sc->structs[i]->name, name)) return sc->structs[i];
    return NULL;
}
static sym *sym_add(glsl_shader *s, const char *name, type ty, int storage, int line)
{
    scope *sc = s->cur;
    for (int i = 0; i < sc->n; i++)
        if (!strcmp(sc->syms[i]->name, name)) {
            if (sc == s->globals && ty_equal(&sc->syms[i]->ty, &ty) && sc->syms[i]->storage == storage) return sc->syms[i];   /* redeclaration (e.g. after a prototype or of a built-in) */
            if (sc == s->globals && sc->syms[i]->bi) return sc->syms[i];
            gl_error(s, line, "'%s' redeclared", name);
        }
    if (!strncmp(name, "gl_", 3) && !s->in_prelude) gl_error(s, line, "'%s': names beginning with gl_ are reserved", name);
    sym *y = ar_alloc(&s->ar, sizeof *y);
    y->name = ar_strdup(&s->ar, name);
    y->ty = ty; y->storage = (u8)storage; y->location = -1; y->line = line; y->reg = -1; y->slot = -1; y->samp_slot = -1;
    if (sc->n == sc->cap) {
        int nc = sc->cap ? sc->cap * 2 : 8;
        sym **ns = ar_alloc(&s->ar, sizeof(sym *) * (size_t)nc);
        if (sc->n) memcpy(ns, sc->syms, sizeof(sym *) * (size_t)sc->n);
        sc->syms = ns; sc->cap = nc;
    }
    sc->syms[sc->n++] = y;
    if (sc == s->globals) {
        if (s->ngsyms == s->gsymcap) {
            int nc = s->gsymcap ? s->gsymcap * 2 : 64;
            sym **ns = ar_alloc(&s->ar, sizeof(sym *) * (size_t)nc);
            if (s->ngsyms) memcpy(ns, s->gsyms, sizeof(sym *) * (size_t)s->ngsyms);
            s->gsyms = ns; s->gsymcap = nc;
        }
        s->gsyms[s->ngsyms++] = y;
    }
    return y;
}

/* ==== nodes ============================================================== */
static node *mk(glsl_shader *s, int kind, int line)
{
    node *n = ar_alloc(&s->ar, sizeof *n);
    n->kind = (u8)kind; n->line = line;
    return n;
}
static node *mk_const(glsl_shader *s, type ty, const float *v, int line)
{
    node *n = mk(s, N_CONST, line);
    n->ty = ty;
    int c = ty_comps(&ty) * (ty.arr > 0 ? ty.arr : 1);
    n->cval = ar_alloc(&s->ar, sizeof(float) * (size_t)c);
    memcpy(n->cval, v, sizeof(float) * (size_t)c);
    return n;
}
static node *mk_scalar(glsl_shader *s, int base, float v, int line) { return mk_const(s, ty_make(base, 1, 1), &v, line); }

static node *parse_expr(glsl_shader *s);
static node *parse_assign(glsl_shader *s);
static node *parse_stmt(glsl_shader *s);
static node *parse_block(glsl_shader *s, int new_scope);

/* ==== type specifiers ==================================================== */
static int parse_basic_type(const char *id, type *t)
{
    static const struct { const char *n; u8 base, rows, cols, samp; } tt[] = {
        { "void", B_VOID, 1, 1, 0 }, { "float", B_FLOAT, 1, 1, 0 }, { "int", B_INT, 1, 1, 0 }, { "uint", B_UINT, 1, 1, 0 }, { "bool", B_BOOL, 1, 1, 0 },
        { "double", B_FLOAT, 1, 1, 0 },
        { "vec2", B_FLOAT, 2, 1, 0 }, { "vec3", B_FLOAT, 3, 1, 0 }, { "vec4", B_FLOAT, 4, 1, 0 },
        { "ivec2", B_INT, 2, 1, 0 }, { "ivec3", B_INT, 3, 1, 0 }, { "ivec4", B_INT, 4, 1, 0 },
        { "uvec2", B_UINT, 2, 1, 0 }, { "uvec3", B_UINT, 3, 1, 0 }, { "uvec4", B_UINT, 4, 1, 0 },
        { "bvec2", B_BOOL, 2, 1, 0 }, { "bvec3", B_BOOL, 3, 1, 0 }, { "bvec4", B_BOOL, 4, 1, 0 },
        { "mat2", B_FLOAT, 2, 2, 0 }, { "mat3", B_FLOAT, 3, 3, 0 }, { "mat4", B_FLOAT, 4, 4, 0 },
        { "mat2x2", B_FLOAT, 2, 2, 0 }, { "mat2x3", B_FLOAT, 3, 2, 0 }, { "mat2x4", B_FLOAT, 4, 2, 0 },
        { "mat3x2", B_FLOAT, 2, 3, 0 }, { "mat3x3", B_FLOAT, 3, 3, 0 }, { "mat3x4", B_FLOAT, 4, 3, 0 },
        { "mat4x2", B_FLOAT, 2, 4, 0 }, { "mat4x3", B_FLOAT, 3, 4, 0 }, { "mat4x4", B_FLOAT, 4, 4, 0 },
        { "sampler1D", B_SAMPLER, 1, 1, PGL_TEX_1D }, { "sampler2D", B_SAMPLER, 1, 1, PGL_TEX_2D }, { "sampler3D", B_SAMPLER, 1, 1, PGL_TEX_3D },
        { "samplerCube", B_SAMPLER, 1, 1, PGL_TEX_CUBE }, { "sampler2DRect", B_SAMPLER, 1, 1, PGL_TEX_RECT },
        { "sampler1DShadow", B_SAMPLER, 1, 1, PGL_TEX_1D | PGL_TEX_SHADOW }, { "sampler2DShadow", B_SAMPLER, 1, 1, PGL_TEX_2D | PGL_TEX_SHADOW },
        { "samplerCubeShadow", B_SAMPLER, 1, 1, PGL_TEX_CUBE | PGL_TEX_SHADOW }, { "sampler2DRectShadow", B_SAMPLER, 1, 1, PGL_TEX_RECT | PGL_TEX_SHADOW },
        { "isampler2D", B_SAMPLER, 1, 1, PGL_TEX_2D }, { "usampler2D", B_SAMPLER, 1, 1, PGL_TEX_2D },
        { "sampler2DArray", B_SAMPLER, 1, 1, PGL_TEX_2D_ARRAY },
    };
    for (size_t i = 0; i < PGL_COUNT(tt); i++)
        if (!strcmp(tt[i].n, id)) { *t = ty_make(tt[i].base, tt[i].rows, tt[i].cols); t->samp = tt[i].samp; return 1; }
    return 0;
}

static int const_int(glsl_shader *s, node *n)
{
    if (n->kind != N_CONST || !ty_is_scalar(&n->ty) || (n->ty.base != B_INT && n->ty.base != B_UINT))
        gl_error(s, n->line, "a constant integer expression is required");
    return (int)n->cval[0];
}

static void parse_array_suffix(glsl_shader *s, type *t)
{
    while (at_p(s, '[')) {
        int line = TOK(s)->line;
        s->pos++;
        if (t->arr) gl_error(s, line, "arrays of arrays are not supported");
        if (accept_p(s, ']')) { t->arr = -1; continue; }
        int n = const_int(s, parse_expr(s));
        if (n <= 0) gl_error(s, line, "array size must be greater than zero");
        if (n > 4096) gl_error(s, line, "array too large");
        t->arr = n;
        expect_p(s, ']');
    }
}

static int is_precision(const char *id) { return !strcmp(id, "lowp") || !strcmp(id, "mediump") || !strcmp(id, "highp"); }

static sdef *parse_struct(glsl_shader *s)
{
    int line = TOK(s)->line;
    sdef *d = ar_alloc(&s->ar, sizeof *d);
    d->name = TOK(s)->kind == TK_IDENT ? expect_ident(s) : (char *)"<anonymous>";
    expect_p(s, '{');
    sfield tmp[128];
    int nf = 0;
    extern int parse_type_spec(glsl_shader *s, type *t);
    while (!accept_p(s, '}')) {
        type bt;
        while (TOK(s)->kind == TK_IDENT && is_precision(TOK(s)->s)) s->pos++;
        if (!parse_type_spec(s, &bt)) gl_error(s, TOK(s)->line, "syntax error: expected a type in struct, got '%s'", tok_text(TOK(s)));
        do {
            type ft = bt;
            char *fname = expect_ident(s);
            parse_array_suffix(s, &ft);
            if (ft.arr < 0) gl_error(s, line, "struct member arrays need a size");
            if (ft.base == B_VOID) gl_error(s, line, "void struct member");
            for (int i = 0; i < nf; i++) if (!strcmp(tmp[i].name, fname)) gl_error(s, line, "duplicate struct member '%s'", fname);
            if (nf >= 128) gl_error(s, line, "too many struct members");
            tmp[nf].name = fname; tmp[nf].ty = ft; nf++;
        } while (accept_p(s, ','));
        expect_p(s, ';');
    }
    if (!nf) gl_error(s, line, "empty struct");
    d->f = ar_alloc(&s->ar, sizeof(sfield) * (size_t)nf);
    memcpy(d->f, tmp, sizeof(sfield) * (size_t)nf);
    d->nf = nf;
    scope *sc = s->cur;
    if (sc->ns == sc->nscap) {
        int nc = sc->nscap ? sc->nscap * 2 : 4;
        sdef **ns = ar_alloc(&s->ar, sizeof(sdef *) * (size_t)nc);
        if (sc->ns) memcpy(ns, sc->structs, sizeof(sdef *) * (size_t)sc->ns);
        sc->structs = ns; sc->nscap = nc;
    }
    sc->structs[sc->ns++] = d;
    return d;
}

/* type_specifier [array]; returns 0 (nothing consumed) if the next token is not a type */
int parse_type_spec(glsl_shader *s, type *t)
{
    if (TOK(s)->kind != TK_IDENT) return 0;
    const char *id = TOK(s)->s;
    if (!strcmp(id, "struct")) {
        s->pos++;
        *t = ty_make(B_STRUCT, 1, 1);
        t->st = parse_struct(s);
    } else if (parse_basic_type(id, t)) {
        s->pos++;
    } else {
        sdef *d = struct_find(s, id);
        if (!d || sym_find(s, id)) return 0;
        s->pos++;
        *t = ty_make(B_STRUCT, 1, 1);
        t->st = d;
    }
    parse_array_suffix(s, t);
    return 1;
}

static int at_type(glsl_shader *s)
{
    if (TOK(s)->kind != TK_IDENT) return 0;
    type t;
    const char *id = TOK(s)->s;
    if (!strcmp(id, "struct") || parse_basic_type(id, &t)) return 1;
    return struct_find(s, id) && !sym_find(s, id);
}

/* ==== qualifiers ========================================================= */
typedef struct { int storage, qual, location, is_const, invariant, any; } quals;
static void parse_quals(glsl_shader *s, quals *q)
{
    memset(q, 0, sizeof *q);
    q->storage = -1; q->location = -1;
    for (;;) {
        if (TOK(s)->kind != TK_IDENT) return;
        const char *id = TOK(s)->s;
        int line = TOK(s)->line;
        if (!strcmp(id, "const")) q->is_const = 1;
        else if (!strcmp(id, "uniform")) q->storage = ST_UNIFORM;
        else if (!strcmp(id, "attribute")) { if (s->stage != GLSL_VERTEX) gl_error(s, line, "'attribute' is only allowed in vertex shaders"); q->storage = ST_IN; }
        else if (!strcmp(id, "varying")) q->storage = s->stage == GLSL_VERTEX ? ST_OUT : ST_IN;
        else if (!strcmp(id, "in")) { q->storage = ST_IN; q->qual |= Q_IN; }
        else if (!strcmp(id, "out")) { q->storage = ST_OUT; q->qual |= Q_OUT; }
        else if (!strcmp(id, "inout")) { q->qual |= Q_IN | Q_OUT; }
        else if (!strcmp(id, "flat")) q->qual |= Q_FLAT;
        else if (!strcmp(id, "noperspective")) q->qual |= Q_NOPERSP;
        else if (!strcmp(id, "smooth") || !strcmp(id, "centroid") || !strcmp(id, "precise") || !strcmp(id, "sample") || is_precision(id)) { }
        else if (!strcmp(id, "invariant")) q->invariant = 1;
        else if (!strcmp(id, "layout")) {
            s->pos++;
            expect_p(s, '(');
            do {
                char *k = expect_ident(s);
                if (accept_p(s, '=')) {
                    int v = const_int(s, parse_assign(s));
                    if (!strcmp(k, "location")) q->location = v;
                }
            } while (accept_p(s, ','));
            expect_p(s, ')');
            q->any = 1;
            continue;
        } else return;
        q->any = 1;
        s->pos++;
    }
}

/* ==== constant folding helpers =========================================== */
static int all_const(node *list) { for (node *n = list; n; n = n->next) if (n->kind != N_CONST) return 0; return 1; }

/* ==== expressions ======================================================== */
static void need_numeric(glsl_shader *s, node *n, const char *what)
{
    if (n->ty.arr || n->ty.base < B_FLOAT || n->ty.base > B_UINT) {
        char b[64];
        ty_name(&n->ty, b, sizeof b);
        gl_error(s, n->line, "operator %s cannot be used on %s", what, b);
    }
}

static int base_join(int a, int b) { return (a == B_FLOAT || b == B_FLOAT) ? B_FLOAT : (a == B_UINT || b == B_UINT) ? B_UINT : B_INT; }

static node *fold_unary(glsl_shader *s, node *n)
{
    node *a = n->a;
    if (a->kind != N_CONST || a->ty.arr || a->ty.base == B_STRUCT) return n;
    int c = ty_comps(&n->ty);
    float v[16];
    for (int i = 0; i < c; i++) {
        float x = a->cval[i];
        switch (n->op) {
        case '-': v[i] = -x; break;
        case '+': v[i] = x; break;
        case '!': v[i] = x == 0.0f; break;
        case '~': v[i] = (float)(~(s32)x); break;
        default: return n;
        }
    }
    return mk_const(s, n->ty, v, n->line);
}

static node *fold_binary(glsl_shader *s, node *n)
{
    node *a = n->a, *b = n->b;
    if (a->kind != N_CONST || b->kind != N_CONST || a->ty.arr || b->ty.arr || a->ty.base == B_STRUCT || b->ty.base == B_STRUCT) return n;
    int ca = ty_comps(&a->ty), cb = ty_comps(&b->ty), c = ty_comps(&n->ty);
    float v[16];
    int op = n->op;
    if (op == '*' && (ty_is_matrix(&a->ty) || ty_is_matrix(&b->ty)) && ca > 1 && cb > 1) {
        /* linear algebra: mat*mat, mat*vec, vec*mat */
        int ar = a->ty.rows, ac = a->ty.cols, br = b->ty.rows, bc = b->ty.cols;
        if (ty_is_vector(&a->ty)) { ac = ar; ar = 1; }          /* row vector */
        for (int col = 0; col < bc; col++)
            for (int row = 0; row < ar; row++) {
                float sum = 0;
                for (int k = 0; k < ac; k++) sum += a->cval[k * ar + row] * b->cval[col * br + k];
                v[col * ar + row] = sum;
            }
        return mk_const(s, n->ty, v, n->line);
    }
    int isint = n->ty.base == B_INT || n->ty.base == B_UINT;
    if (op == TP_EQ || op == TP_NE) {
        int eq = 1;
        for (int i = 0; i < ca; i++) if (a->cval[i] != b->cval[i]) eq = 0;
        v[0] = op == TP_EQ ? eq : !eq;
        return mk_const(s, n->ty, v, n->line);
    }
    int opint = (a->ty.base != B_FLOAT && b->ty.base != B_FLOAT);
    for (int i = 0; i < c; i++) {
        float x = a->cval[ca == 1 ? 0 : i], y = b->cval[cb == 1 ? 0 : i];
        switch (op) {
        case '+': v[i] = x + y; break;
        case '-': v[i] = x - y; break;
        case '*': v[i] = x * y; break;
        case '/':
            if (isint) { if (y == 0) gl_error(s, n->line, "division by zero in a constant expression"); v[i] = (float)((s32)x / (s32)y); }
            else v[i] = x / y;
            break;
        case '%': if (y == 0) gl_error(s, n->line, "division by zero in a constant expression"); v[i] = (float)((s32)x % (s32)y); break;
        case '<': v[i] = x < y; break;
        case '>': v[i] = x > y; break;
        case TP_LE: v[i] = x <= y; break;
        case TP_GE: v[i] = x >= y; break;
        case TP_ANDAND: v[i] = x != 0 && y != 0; break;
        case TP_OROR: v[i] = x != 0 || y != 0; break;
        case TP_XORXOR: v[i] = (x != 0) != (y != 0); break;
        case '&': v[i] = (float)((s32)x & (s32)y); break;
        case '|': v[i] = (float)((s32)x | (s32)y); break;
        case '^': v[i] = (float)((s32)x ^ (s32)y); break;
        case TP_SHL: v[i] = (float)((s32)x << ((s32)y & 31)); break;
        case TP_SHR: v[i] = (float)((s32)x >> ((s32)y & 31)); break;
        default: return n;
        }
    }
    (void)opint;
    return mk_const(s, n->ty, v, n->line);
}

static void bad_operands(glsl_shader *s, int line, const char *op, const type *a, const type *b)
{
    char x[64], y[64];
    ty_name(a, x, sizeof x); ty_name(b, y, sizeof y);
    gl_error(s, line, "operator %s cannot be used between %s and %s", op, x, y);
}

static const char *op_text(int op)
{
    static tok t;
    t.kind = TK_PUNCT; t.op = op; t.s = NULL;
    return tok_text(&t);
}

/* the type of a (op) b for arithmetic */
static type arith_type(glsl_shader *s, int op, node *a, node *b, int line)
{
    need_numeric(s, a, op_text(op)); need_numeric(s, b, op_text(op));
    const type *ta = &a->ty, *tb = &b->ty;
    int base = base_join(ta->base, tb->base);
    type r;
    if (op == '*' && ty_is_matrix(ta) && ty_is_matrix(tb)) {
        if (ta->cols != tb->rows) bad_operands(s, line, "*", ta, tb);
        return ty_make(B_FLOAT, ta->rows, tb->cols);
    }
    if (op == '*' && ty_is_matrix(ta) && ty_is_vector(tb)) {
        if (ta->cols != tb->rows) bad_operands(s, line, "*", ta, tb);
        return ty_make(B_FLOAT, ta->rows, 1);
    }
    if (op == '*' && ty_is_vector(ta) && ty_is_matrix(tb)) {
        if (ta->rows != tb->rows) bad_operands(s, line, "*", ta, tb);
        return ty_make(B_FLOAT, tb->cols, 1);
    }
    if (ty_is_scalar(ta)) { r = *tb; r.base = (u8)base; return r; }
    if (ty_is_scalar(tb)) { r = *ta; r.base = (u8)base; return r; }
    if (ta->rows != tb->rows || ta->cols != tb->cols) bad_operands(s, line, op_text(op), ta, tb);
    r = *ta; r.base = (u8)base;
    return r;
}

static void check_assignable(glsl_shader *s, node *n)
{
    switch (n->kind) {
    case N_VAR:
        if (n->sym->storage == ST_CONST || n->sym->storage == ST_UNIFORM || (n->sym->qual & Q_CONST))
            gl_error(s, n->line, "'%s' cannot be assigned to (it is %s)", n->sym->name, n->sym->storage == ST_UNIFORM ? "a uniform" : "const");
        if ((n->sym->storage == ST_IN || n->sym->storage == ST_BUILTIN_IN) && s->cur_fn)
            gl_error(s, n->line, "'%s' cannot be assigned to (it is an input)", n->sym->name);
        return;
    case N_SWZ:
        for (int i = 0; i < n->nswz; i++) for (int j = i + 1; j < n->nswz; j++)
            if (n->swz[i] == n->swz[j]) gl_error(s, n->line, "a swizzle with repeated components cannot be assigned to");
        check_assignable(s, n->a);
        return;
    case N_FIELD: case N_INDEX: check_assignable(s, n->a); return;
    default: gl_error(s, n->line, "the left side of an assignment must be a variable");
    }
}

static int convertible(const type *from, const type *to)
{
    if (ty_equal(from, to)) return 1;
    if (from->arr != to->arr || from->base == B_STRUCT || to->base == B_STRUCT) return 0;
    if (from->rows != to->rows || from->cols != to->cols) return 0;
    if ((from->base == B_INT || from->base == B_UINT) && (to->base == B_FLOAT || to->base == B_UINT || to->base == B_INT)) return 1;
    return 0;
}

static void check_convert(glsl_shader *s, node *n, const type *to, const char *what)
{
    if (!convertible(&n->ty, to)) {
        char x[64], y[64];
        ty_name(&n->ty, x, sizeof x); ty_name(to, y, sizeof y);
        gl_error(s, n->line, "%s: cannot convert from %s to %s", what, x, y);
    }
}

/* ---- built-in functions ---- */
typedef struct { const char *name; u16 id; u8 sig; u8 flags; } bfdef;
enum { SG_G1, SG_G1I /* float or int */, SG_G2 /* (g, g|float) */, SG_G2S /* (g|float first, g): step */, SG_G2X /* both g */,
       SG_CLAMP, SG_MIX, SG_SSTEP, SG_LEN, SG_DIST, SG_DOT, SG_CROSS, SG_FACE, SG_REFR, SG_MAT1, SG_MATM, SG_REL, SG_BV,
       SG_NOTV, SG_FTRANS, SG_TEX, SG_OUTER, SG_ATAN, SG_BITS, SG_FMA };
#define TF_PROJ 1
#define TF_LOD 2
#define TF_SHADOW_VEC4 4      /* shadow2D(): returns vec4 */
#define TF_GRAD 8
#define TF_FETCH 16
#define TF_SIZE 32
static const bfdef bftab[] = {
    { "radians", BF_RADIANS, SG_G1, 0 }, { "degrees", BF_DEGREES, SG_G1, 0 }, { "sin", BF_SIN, SG_G1, 0 }, { "cos", BF_COS, SG_G1, 0 },
    { "tan", BF_TAN, SG_G1, 0 }, { "asin", BF_ASIN, SG_G1, 0 }, { "acos", BF_ACOS, SG_G1, 0 }, { "atan", BF_ATAN, SG_ATAN, 0 },
    { "sinh", BF_SINH, SG_G1, 0 }, { "cosh", BF_COSH, SG_G1, 0 }, { "tanh", BF_TANH, SG_G1, 0 },
    { "pow", BF_POW, SG_G2X, 0 }, { "exp", BF_EXP, SG_G1, 0 }, { "log", BF_LOG, SG_G1, 0 }, { "exp2", BF_EXP2, SG_G1, 0 },
    { "log2", BF_LOG2, SG_G1, 0 }, { "sqrt", BF_SQRT, SG_G1, 0 }, { "inversesqrt", BF_INVSQRT, SG_G1, 0 },
    { "abs", BF_ABS, SG_G1I, 0 }, { "sign", BF_SIGN, SG_G1I, 0 }, { "floor", BF_FLOOR, SG_G1, 0 }, { "ceil", BF_CEIL, SG_G1, 0 },
    { "fract", BF_FRACT, SG_G1, 0 }, { "trunc", BF_TRUNC, SG_G1, 0 }, { "round", BF_ROUND, SG_G1, 0 }, { "roundEven", BF_ROUNDEVEN, SG_G1, 0 },
    { "mod", BF_MOD, SG_G2, 0 }, { "min", BF_MIN, SG_G2, 1 }, { "max", BF_MAX, SG_G2, 1 }, { "clamp", BF_CLAMP, SG_CLAMP, 0 },
    { "mix", BF_MIX, SG_MIX, 0 }, { "step", BF_STEP, SG_G2S, 0 }, { "smoothstep", BF_SMOOTHSTEP, SG_SSTEP, 0 },
    { "isnan", BF_ISNAN, SG_BITS, 0 }, { "isinf", BF_ISINF, SG_BITS, 0 },
    { "length", BF_LENGTH, SG_LEN, 0 }, { "distance", BF_DISTANCE, SG_DIST, 0 }, { "dot", BF_DOT, SG_DOT, 0 }, { "cross", BF_CROSS, SG_CROSS, 0 },
    { "normalize", BF_NORMALIZE, SG_G1, 0 }, { "faceforward", BF_FACEFORWARD, SG_FACE, 0 }, { "reflect", BF_REFLECT, SG_G2X, 0 },
    { "refract", BF_REFRACT, SG_REFR, 0 }, { "matrixCompMult", BF_MATCOMPMULT, SG_MATM, 0 }, { "transpose", BF_TRANSPOSE, SG_MAT1, 0 },
    { "determinant", BF_DETERMINANT, SG_MAT1, 0 }, { "inverse", BF_INVERSE, SG_MAT1, 0 }, { "outerProduct", BF_OUTERPRODUCT, SG_OUTER, 0 },
    { "lessThan", BF_LT, SG_REL, 0 }, { "lessThanEqual", BF_LE, SG_REL, 0 }, { "greaterThan", BF_GT, SG_REL, 0 },
    { "greaterThanEqual", BF_GE, SG_REL, 0 }, { "equal", BF_EQ, SG_REL, 1 }, { "notEqual", BF_NE, SG_REL, 1 },
    { "any", BF_ANY, SG_BV, 0 }, { "all", BF_ALL, SG_BV, 0 }, { "not", BF_NOT, SG_NOTV, 0 },
    { "dFdx", BF_DFDX, SG_G1, 2 }, { "dFdy", BF_DFDY, SG_G1, 2 }, { "fwidth", BF_FWIDTH, SG_G1, 2 }, { "ftransform", BF_FTRANSFORM, SG_FTRANS, 0 },
    { "fma", BF_FMA, SG_FMA, 0 },
    { "texture", BF_TEX, SG_TEX, 0 }, { "textureProj", BF_TEX, SG_TEX, TF_PROJ }, { "textureLod", BF_TEX, SG_TEX, TF_LOD },
    { "textureProjLod", BF_TEX, SG_TEX, TF_PROJ | TF_LOD }, { "textureGrad", BF_TEX, SG_TEX, TF_GRAD },
    { "texelFetch", BF_TEX, SG_TEX, TF_FETCH }, { "textureSize", BF_TEX, SG_TEX, TF_SIZE },
    { "texture1D", BF_TEX, SG_TEX, 0 }, { "texture1DProj", BF_TEX, SG_TEX, TF_PROJ }, { "texture1DLod", BF_TEX, SG_TEX, TF_LOD },
    { "texture2D", BF_TEX, SG_TEX, 0 }, { "texture2DProj", BF_TEX, SG_TEX, TF_PROJ }, { "texture2DLod", BF_TEX, SG_TEX, TF_LOD },
    { "texture2DProjLod", BF_TEX, SG_TEX, TF_PROJ | TF_LOD }, { "texture3D", BF_TEX, SG_TEX, 0 }, { "texture3DProj", BF_TEX, SG_TEX, TF_PROJ },
    { "texture3DLod", BF_TEX, SG_TEX, TF_LOD }, { "textureCube", BF_TEX, SG_TEX, 0 }, { "textureCubeLod", BF_TEX, SG_TEX, TF_LOD },
    { "texture2DRect", BF_TEX, SG_TEX, 0 }, { "texture2DRectProj", BF_TEX, SG_TEX, TF_PROJ },
    { "shadow1D", BF_TEX, SG_TEX, TF_SHADOW_VEC4 }, { "shadow2D", BF_TEX, SG_TEX, TF_SHADOW_VEC4 },
    { "shadow1DProj", BF_TEX, SG_TEX, TF_SHADOW_VEC4 | TF_PROJ }, { "shadow2DProj", BF_TEX, SG_TEX, TF_SHADOW_VEC4 | TF_PROJ },
    { "shadow2DLod", BF_TEX, SG_TEX, TF_SHADOW_VEC4 | TF_LOD },
    { "texture2DLodEXT", BF_TEX, SG_TEX, TF_LOD }, { "texture2DGradEXT", BF_TEX, SG_TEX, TF_GRAD }, { "texture2DGradARB", BF_TEX, SG_TEX, TF_GRAD },
    { "textureCubeLodEXT", BF_TEX, SG_TEX, TF_LOD },
};

static int is_fgen(const type *t) { return !t->arr && t->base == B_FLOAT && t->cols == 1; }
static int is_gen(const type *t) { return !t->arr && t->base >= B_FLOAT && t->base <= B_UINT && t->cols == 1; }

static node *builtin_call(glsl_shader *s, const char *name, node *args, int nargs, int line)
{
    const bfdef *d = NULL;
    for (size_t i = 0; i < PGL_COUNT(bftab); i++) if (!strcmp(bftab[i].name, name)) { d = &bftab[i]; break; }
    if (!d) return NULL;
    node *a0 = args, *a1 = a0 ? a0->next : NULL, *a2 = a1 ? a1->next : NULL;
    node *n = mk(s, N_BUILTIN, line);
    n->op = d->id; n->a = args;
    type r = ty_make(B_FLOAT, 1, 1);
    int ok = 0;
    #define FL(t) ({ type x_ = (t); x_.base = B_FLOAT; x_; })
    switch (d->sig) {
    case SG_G1: ok = nargs == 1 && is_gen(&a0->ty); if (ok) r = FL(a0->ty); break;
    case SG_G1I: ok = nargs == 1 && is_gen(&a0->ty); if (ok) r = a0->ty; break;
    case SG_ATAN: ok = (nargs == 1 && is_gen(&a0->ty)) || (nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == a1->ty.rows); if (ok) r = FL(a0->ty); break;
    case SG_G2X: ok = nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == a1->ty.rows; if (ok) r = FL(a0->ty); break;
    case SG_G2: ok = nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && (a0->ty.rows == a1->ty.rows || a1->ty.rows == 1);
        if (ok) { r = a0->ty; if (!d->flags || a1->ty.base == B_FLOAT) r.base = d->flags ? base_join(a0->ty.base, a1->ty.base) : B_FLOAT; }
        break;
    case SG_G2S: ok = nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && (a0->ty.rows == a1->ty.rows || a0->ty.rows == 1); if (ok) r = FL(a1->ty); break;
    case SG_CLAMP: ok = nargs == 3 && is_gen(&a0->ty) && is_gen(&a1->ty) && is_gen(&a2->ty) && (a1->ty.rows == a0->ty.rows || a1->ty.rows == 1) && a1->ty.rows == a2->ty.rows;
        if (ok) { r = a0->ty; r.base = (u8)base_join(a0->ty.base, base_join(a1->ty.base, a2->ty.base)); }
        break;
    case SG_MIX: ok = nargs == 3 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == a1->ty.rows && !a2->ty.arr && a2->ty.cols == 1 &&
                      (a2->ty.rows == a0->ty.rows || a2->ty.rows == 1) && a2->ty.base != B_STRUCT && a2->ty.base != B_SAMPLER;
        if (ok) r = FL(a0->ty);
        break;
    case SG_FMA: ok = nargs == 3 && is_gen(&a0->ty) && ty_equal(&a0->ty, &a1->ty) && ty_equal(&a0->ty, &a2->ty); if (ok) r = a0->ty; break;
    case SG_SSTEP: ok = nargs == 3 && is_gen(&a0->ty) && is_gen(&a1->ty) && is_gen(&a2->ty) && a0->ty.rows == a1->ty.rows && (a0->ty.rows == a2->ty.rows || a0->ty.rows == 1);
        if (ok) r = FL(a2->ty);
        break;
    case SG_BITS: ok = nargs == 1 && is_fgen(&a0->ty); if (ok) { r = a0->ty; r.base = B_BOOL; } break;
    case SG_LEN: ok = nargs == 1 && is_gen(&a0->ty); break;
    case SG_DIST: case SG_DOT: ok = nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == a1->ty.rows; break;
    case SG_CROSS: ok = nargs == 2 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == 3 && a1->ty.rows == 3; r = ty_make(B_FLOAT, 3, 1); break;
    case SG_FACE: ok = nargs == 3 && is_gen(&a0->ty) && is_gen(&a1->ty) && is_gen(&a2->ty) && a0->ty.rows == a1->ty.rows && a0->ty.rows == a2->ty.rows; if (ok) r = FL(a0->ty); break;
    case SG_REFR: ok = nargs == 3 && is_gen(&a0->ty) && is_gen(&a1->ty) && a0->ty.rows == a1->ty.rows && ty_is_scalar(&a2->ty); if (ok) r = FL(a0->ty); break;
    case SG_MAT1: ok = nargs == 1 && ty_is_matrix(&a0->ty) && (d->id == BF_TRANSPOSE || a0->ty.rows == a0->ty.cols);
        if (ok) r = d->id == BF_TRANSPOSE ? ty_make(B_FLOAT, a0->ty.cols, a0->ty.rows) : d->id == BF_DETERMINANT ? ty_make(B_FLOAT, 1, 1) : a0->ty;
        break;
    case SG_MATM: ok = nargs == 2 && ty_is_matrix(&a0->ty) && ty_equal(&a0->ty, &a1->ty); if (ok) r = a0->ty; break;
    case SG_OUTER: ok = nargs == 2 && ty_is_vector(&a0->ty) && ty_is_vector(&a1->ty); if (ok) r = ty_make(B_FLOAT, a0->ty.rows, a1->ty.rows); break;
    case SG_REL: ok = nargs == 2 && ty_is_vector(&a0->ty) && ty_is_vector(&a1->ty) && a0->ty.rows == a1->ty.rows && (d->flags || a0->ty.base != B_BOOL);
        if (ok) r = ty_make(B_BOOL, a0->ty.rows, 1);
        break;
    case SG_BV: ok = nargs == 1 && ty_is_vector(&a0->ty) && a0->ty.base == B_BOOL; r = ty_make(B_BOOL, 1, 1); break;
    case SG_NOTV: ok = nargs == 1 && ty_is_vector(&a0->ty) && a0->ty.base == B_BOOL; if (ok) r = a0->ty; break;
    case SG_FTRANS: ok = nargs == 0 && s->stage == GLSL_VERTEX; r = ty_make(B_FLOAT, 4, 1);
        if (ok) { sym_find(s, "gl_ModelViewProjectionMatrix")->used = 1; sym_find(s, "gl_Vertex")->used = 1; }
        break;
    case SG_TEX: {
        if (nargs < 1 || a0->ty.base != B_SAMPLER || a0->ty.arr) break;
        int tgt = a0->ty.samp & 15, shadow = a0->ty.samp & PGL_TEX_SHADOW, fl = d->flags;
        /* the legacy names fix the sampler type */
        if (!strncmp(name, "texture1D", 9) && tgt != PGL_TEX_1D) break;
        if (!strncmp(name, "texture2D", 9) && strncmp(name, "texture2DRect", 13) && tgt != PGL_TEX_2D) break;
        if (!strncmp(name, "texture3D", 9) && tgt != PGL_TEX_3D) break;
        if (!strncmp(name, "textureCube", 11) && tgt != PGL_TEX_CUBE) break;
        if (!strncmp(name, "shadow", 6) && !shadow) break;
        static const int dims[] = { 1, 2, 3, 3, 2, 3 };
        int dim = dims[tgt];
        if (fl & TF_SIZE) {
            ok = (nargs == 1 || (nargs == 2 && ty_is_scalar(&a1->ty)));
            r = ty_make(B_INT, tgt == PGL_TEX_CUBE ? 2 : dim, 1);
        } else if (fl & TF_FETCH) {
            ok = nargs >= 2 && nargs <= 3 && is_gen(&a1->ty) && a1->ty.rows == dim;
            r = ty_make(B_FLOAT, 4, 1);
        } else {
            int need = dim + (shadow ? 1 : 0);
            if (shadow && tgt == PGL_TEX_1D) need = 3;
            if (nargs < 2 || !is_gen(&a1->ty)) break;
            int have = a1->ty.rows;
            if (fl & TF_PROJ) ok = have > need || (have == 4);
            else ok = have == need;
            int extra = nargs - 2;
            if (fl & TF_GRAD) ok = ok && extra == 2;
            else if (fl & TF_LOD) ok = ok && extra == 1 && ty_is_scalar(&a2->ty);
            else ok = ok && (extra == 0 || (extra == 1 && ty_is_scalar(&a2->ty)));   /* optional bias */
            r = (shadow && !(fl & TF_SHADOW_VEC4)) ? ty_make(B_FLOAT, 1, 1) : ty_make(B_FLOAT, 4, 1);
        }
        n->field = fl;
        break;
    }
    }
    if (!ok) gl_error(s, line, "no matching overload of built-in function '%s' for these arguments", name);
    if ((d->flags & 2) && d->sig == SG_G1 && s->stage != GLSL_FRAGMENT) gl_error(s, line, "'%s' is only available in fragment shaders", name);
    n->ty = r;
    return n;
}

/* ---- constructors ---- */
static node *make_ctor(glsl_shader *s, type t, node *args, int nargs, int line)
{
    node *n = mk(s, N_CTOR, line);
    n->ty = t; n->a = args;
    if (t.base == B_VOID || t.base == B_SAMPLER) gl_error(s, line, "this type cannot be constructed");
    if (t.arr) {
        if (t.arr < 0) { t.arr = nargs; n->ty = t; }
        if (nargs != t.arr) gl_error(s, line, "array constructor needs %d arguments", t.arr);
        type e = ty_elem(&t);
        for (node *a = args; a; a = a->next) check_convert(s, a, &e, "array constructor");
        return n;
    }
    if (t.base == B_STRUCT) {
        if (nargs != t.st->nf) gl_error(s, line, "constructor of struct %s needs %d arguments", t.st->name, t.st->nf);
        int i = 0;
        for (node *a = args; a; a = a->next, i++) check_convert(s, a, &t.st->f[i].ty, "struct constructor");
        return n;
    }
    if (!nargs) gl_error(s, line, "constructor needs arguments");
    int need = ty_comps(&t), have = 0;
    for (node *a = args; a; a = a->next) {
        if (a->ty.arr || a->ty.base == B_STRUCT || a->ty.base == B_SAMPLER || a->ty.base == B_VOID) gl_error(s, line, "bad constructor argument");
        have += ty_comps(&a->ty);
    }
    if (nargs == 1 && ty_is_scalar(&args->ty)) { /* replicate / diagonal */ }
    else if (nargs == 1 && ty_is_matrix(&args->ty) && ty_is_matrix(&t)) { /* matrix from matrix */ }
    else {
        if (have < need) gl_error(s, line, "not enough components to construct this type (%d of %d)", have, need);
        int before = 0;
        for (node *a = args; a; a = a->next) { if (before >= need) gl_error(s, line, "too many arguments in constructor"); before += ty_comps(&a->ty); }
        if (ty_is_matrix(&t)) for (node *a = args; a; a = a->next) if (ty_is_matrix(&a->ty)) gl_error(s, line, "a matrix can only be constructed from one matrix");
    }
    /* fold */
    if (all_const(args)) {
        float v[16], src[64];
        int k = 0;
        for (node *a = args; a; a = a->next) for (int i = 0; i < ty_comps(&a->ty) && k < 64; i++) src[k++] = a->cval[i];
        if (nargs == 1 && ty_is_scalar(&args->ty)) {
            for (int i = 0; i < need; i++) v[i] = ty_is_matrix(&t) ? ((i / t.rows) == (i % t.rows) ? src[0] : 0) : src[0];
        } else if (nargs == 1 && ty_is_matrix(&args->ty) && ty_is_matrix(&t)) {
            for (int c = 0; c < t.cols; c++) for (int r = 0; r < t.rows; r++)
                v[c * t.rows + r] = (c < args->ty.cols && r < args->ty.rows) ? src[c * args->ty.rows + r] : (c == r ? 1.0f : 0.0f);
        } else for (int i = 0; i < need; i++) v[i] = src[i];
        for (int i = 0; i < need; i++) {
            if (t.base == B_INT || t.base == B_UINT) v[i] = (float)(s32)v[i];
            else if (t.base == B_BOOL) v[i] = v[i] != 0;
        }
        return mk_const(s, t, v, line);
    }
    return n;
}

/* ---- calls ---- */
static node *parse_call(glsl_shader *s, const char *name, type *ctor_type, int line)
{
    node *args = NULL, **tail = &args;
    int nargs = 0;
    if (!accept_p(s, ')')) {
        if (at_id(s, "void") && s->toks[s->pos + 1].kind == TK_PUNCT && s->toks[s->pos + 1].op == ')') s->pos += 2;
        else {
            do { node *a = parse_assign(s); *tail = a; tail = &a->next; nargs++; } while (accept_p(s, ','));
            expect_p(s, ')');
        }
    }
    if (ctor_type) return make_ctor(s, *ctor_type, args, nargs, line);
    /* user functions first (they may hide built-ins) */
    func *best = NULL;
    int found_name = 0;
    for (int i = 0; i < s->nfuncs; i++) {
        for (func *f = s->funcs[i]; f; f = f->next) {
            if (strcmp(f->name, name)) break;
            found_name = 1;
            if (f->nparams != nargs) continue;
            int exact = 1, okc = 1, k = 0;
            for (node *a = args; a; a = a->next, k++) {
                if (!ty_equal(&a->ty, &f->params[k]->ty)) exact = 0;
                if (!convertible(&a->ty, &f->params[k]->ty)) okc = 0;
            }
            if (exact) { best = f; goto done; }
            if (okc && !best) best = f;
        }
    }
done:
    if (best) {
        node *n = mk(s, N_CALL, line);
        n->fn = best; n->a = args; n->ty = best->ret;
        int k = 0;
        for (node *a = args; a; a = a->next, k++) if (best->params[k]->qual & Q_OUT) check_assignable(s, a);
        return n;
    }
    node *b = builtin_call(s, name, args, nargs, line);
    if (b) return b;
    if (found_name) gl_error(s, line, "no matching overload of function '%s'", name);
    gl_error(s, line, "'%s': no such function", name);
}

static node *parse_primary(glsl_shader *s)
{
    tok *t = TOK(s);
    int line = t->line;
    if (t->kind == TK_INT) { s->pos++; return mk_scalar(s, B_INT, (float)t->ival, line); }
    if (t->kind == TK_UINT) { s->pos++; return mk_scalar(s, B_UINT, (float)t->ival, line); }
    if (t->kind == TK_FLOAT) { s->pos++; return mk_scalar(s, B_FLOAT, (float)t->fval, line); }
    if (accept_p(s, '(')) { node *e = parse_expr(s); expect_p(s, ')'); return e; }
    if (t->kind == TK_IDENT) {
        if (!strcmp(t->s, "true")) { s->pos++; return mk_scalar(s, B_BOOL, 1, line); }
        if (!strcmp(t->s, "false")) { s->pos++; return mk_scalar(s, B_BOOL, 0, line); }
        type ct;
        if (at_type(s)) {
            if (!parse_type_spec(s, &ct)) gl_error(s, line, "syntax error");
            expect_p(s, '(');
            return parse_call(s, NULL, &ct, line);
        }
        s->pos++;
        if (accept_p(s, '(')) return parse_call(s, t->s, NULL, line);
        sym *y = sym_find(s, t->s);
        if (!y) gl_error(s, line, "'%s': undeclared identifier", t->s);
        y->used = 1;
        if (y->storage == ST_CONST && y->cval && y->ty.base != B_STRUCT) return mk_const(s, y->ty, y->cval, line);
        node *n = mk(s, N_VAR, line);
        n->sym = y; n->ty = y->ty;
        return n;
    }
    gl_error(s, line, "syntax error: unexpected '%s'", tok_text(t));
}

static node *parse_postfix(glsl_shader *s)
{
    node *e = parse_primary(s);
    for (;;) {
        int line = TOK(s)->line;
        if (accept_p(s, '[')) {
            node *i = parse_expr(s);
            expect_p(s, ']');
            if (!ty_is_scalar(&i->ty) || (i->ty.base != B_INT && i->ty.base != B_UINT)) gl_error(s, line, "an array index must be an integer");
            if (!e->ty.arr && !ty_is_matrix(&e->ty) && !ty_is_vector(&e->ty)) gl_error(s, line, "this value cannot be indexed");
            int lim = e->ty.arr ? e->ty.arr : ty_is_matrix(&e->ty) ? e->ty.cols : e->ty.rows;
            if (i->kind == N_CONST && lim > 0 && ((int)i->cval[0] < 0 || (int)i->cval[0] >= lim)) gl_error(s, line, "index %d is out of range (size %d)", (int)i->cval[0], lim);
            type et = ty_elem(&e->ty);
            if (e->kind == N_CONST && i->kind == N_CONST) {
                int c = ty_comps(&et);
                e = mk_const(s, et, e->cval + (int)i->cval[0] * c, line);
                continue;
            }
            node *n = mk(s, N_INDEX, line);
            n->a = e; n->b = i; n->ty = et;
            e = n;
        } else if (accept_p(s, '.')) {
            char *f = expect_ident(s);
            if (at_p(s, '(') && !strcmp(f, "length")) {
                s->pos++; expect_p(s, ')');
                if (!e->ty.arr) gl_error(s, line, "length() needs an array");
                e = mk_scalar(s, B_INT, (float)e->ty.arr, line);
                continue;
            }
            if (e->ty.base == B_STRUCT && !e->ty.arr) {
                int k = -1;
                for (int i = 0; i < e->ty.st->nf; i++) if (!strcmp(e->ty.st->f[i].name, f)) k = i;
                if (k < 0) gl_error(s, line, "struct %s has no member '%s'", e->ty.st->name, f);
                node *n = mk(s, N_FIELD, line);
                n->a = e; n->field = k; n->ty = e->ty.st->f[k].ty;
                e = n;
            } else if ((ty_is_vector(&e->ty) || ty_is_scalar(&e->ty)) && !e->ty.arr) {
                int len = (int)strlen(f), set = -1;
                if (len < 1 || len > 4) gl_error(s, line, "bad swizzle '%s'", f);
                node *n = mk(s, N_SWZ, line);
                for (int i = 0; i < len; i++) {
                    static const char *sets[3] = { "xyzw", "rgba", "stpq" };
                    int found = 0;
                    for (int q = 0; q < 3; q++) {
                        const char *p = strchr(sets[q], f[i]);
                        if (p) { if (set >= 0 && set != q) gl_error(s, line, "swizzle '%s' mixes component sets", f); set = q; n->swz[i] = (u8)(p - sets[q]); found = 1; break; }
                    }
                    if (!found) gl_error(s, line, "bad swizzle '%s'", f);
                    if (n->swz[i] >= e->ty.rows) gl_error(s, line, "swizzle '%s' selects a component the vector does not have", f);
                }
                n->nswz = (u8)len; n->a = e;
                n->ty = ty_make(e->ty.base, len, 1);
                if (e->kind == N_CONST) {
                    float v[4];
                    for (int i = 0; i < len; i++) v[i] = e->cval[n->swz[i]];
                    e = mk_const(s, n->ty, v, line);
                } else e = n;
            } else gl_error(s, line, "'.%s': this value has no members", f);
        } else if (at_p(s, TP_INC) || at_p(s, TP_DEC)) {
            int inc = TOK(s)->op == TP_INC;
            s->pos++;
            need_numeric(s, e, inc ? "++" : "--");
            check_assignable(s, e);
            node *n = mk(s, inc ? N_POSTINC : N_POSTDEC, line);
            n->a = e; n->ty = e->ty;
            e = n;
        } else return e;
    }
}

static node *parse_unary(glsl_shader *s)
{
    int line = TOK(s)->line;
    if (at_p(s, TP_INC) || at_p(s, TP_DEC)) {
        int inc = TOK(s)->op == TP_INC;
        s->pos++;
        node *e = parse_unary(s);
        need_numeric(s, e, inc ? "++" : "--");
        check_assignable(s, e);
        node *n = mk(s, inc ? N_PREINC : N_PREDEC, line);
        n->a = e; n->ty = e->ty;
        return n;
    }
    if (at_p(s, '-') || at_p(s, '+') || at_p(s, '!') || at_p(s, '~')) {
        int op = TOK(s)->op;
        s->pos++;
        node *e = parse_unary(s);
        if (op == '!') { if (!ty_is_scalar(&e->ty) || e->ty.base != B_BOOL) gl_error(s, line, "operator ! needs a bool"); }
        else if (op == '~') { if (e->ty.arr || (e->ty.base != B_INT && e->ty.base != B_UINT)) gl_error(s, line, "operator ~ needs an integer"); }
        else need_numeric(s, e, op == '-' ? "-" : "+");
        node *n = mk(s, N_UNOP, line);
        n->op = op; n->a = e; n->ty = e->ty;
        return fold_unary(s, n);
    }
    return parse_postfix(s);
}

static int bin_prec(int op)
{
    switch (op) {
    case '*': case '/': case '%': return 11;
    case '+': case '-': return 10;
    case TP_SHL: case TP_SHR: return 9;
    case '<': case '>': case TP_LE: case TP_GE: return 8;
    case TP_EQ: case TP_NE: return 7;
    case '&': return 6;
    case '^': return 5;
    case '|': return 4;
    case TP_ANDAND: return 3;
    case TP_XORXOR: return 2;
    case TP_OROR: return 1;
    }
    return 0;
}

static node *make_binop(glsl_shader *s, int op, node *l, node *r, int line)
{
    node *n = mk(s, N_BINOP, line);
    n->op = op; n->a = l; n->b = r;
    switch (op) {
    case '*': case '/': case '+': case '-': n->ty = arith_type(s, op, l, r, line); break;
    case '%': case '&': case '|': case '^': case TP_SHL: case TP_SHR:
        if (l->ty.arr || r->ty.arr || (l->ty.base != B_INT && l->ty.base != B_UINT) || (r->ty.base != B_INT && r->ty.base != B_UINT) || l->ty.cols > 1)
            bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        if (l->ty.rows != r->ty.rows && l->ty.rows != 1 && r->ty.rows != 1) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        n->ty = l->ty.rows >= r->ty.rows ? l->ty : r->ty;
        break;
    case '<': case '>': case TP_LE: case TP_GE:
        if (!ty_is_scalar(&l->ty) || !ty_is_scalar(&r->ty) || l->ty.base == B_BOOL || r->ty.base == B_BOOL) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        n->ty = ty_make(B_BOOL, 1, 1);
        break;
    case TP_EQ: case TP_NE:
        if (!convertible(&l->ty, &r->ty) && !convertible(&r->ty, &l->ty)) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        if (l->ty.base == B_SAMPLER) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        n->ty = ty_make(B_BOOL, 1, 1);
        break;
    case TP_ANDAND: case TP_OROR: case TP_XORXOR:
        if (!ty_is_scalar(&l->ty) || !ty_is_scalar(&r->ty) || l->ty.base != B_BOOL || r->ty.base != B_BOOL) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        n->ty = ty_make(B_BOOL, 1, 1);
        break;
    }
    return fold_binary(s, n);
}

static node *parse_binary(glsl_shader *s, int minp)
{
    node *l = parse_unary(s);
    for (;;) {
        if (TOK(s)->kind != TK_PUNCT) return l;
        int op = TOK(s)->op, p = bin_prec(op), line = TOK(s)->line;
        if (!p || p < minp) return l;
        s->pos++;
        node *r = parse_binary(s, p + 1);
        l = make_binop(s, op, l, r, line);
    }
}

static node *parse_ternary(glsl_shader *s)
{
    node *c = parse_binary(s, 1);
    int line = TOK(s)->line;
    if (!accept_p(s, '?')) return c;
    if (!ty_is_scalar(&c->ty) || c->ty.base != B_BOOL) gl_error(s, line, "the condition of ?: must be a bool");
    node *a = parse_expr(s);
    expect_p(s, ':');
    node *b = parse_assign(s);
    type rt = a->ty;
    if (!ty_equal(&a->ty, &b->ty)) {
        if (convertible(&a->ty, &b->ty)) rt = b->ty;
        else if (convertible(&b->ty, &a->ty)) rt = a->ty;
        else bad_operands(s, line, "?:", &a->ty, &b->ty);
    }
    if (c->kind == N_CONST) { node *r = c->cval[0] != 0 ? a : b; if (r->kind == N_CONST) return mk_const(s, rt, r->cval, line); }
    node *n = mk(s, N_TERN, line);
    n->a = c; n->b = a; n->c = b; n->ty = rt;
    return n;
}

static node *parse_assign(glsl_shader *s)
{
    node *l = parse_ternary(s);
    if (TOK(s)->kind != TK_PUNCT) return l;
    int op = TOK(s)->op, line = TOK(s)->line, bop = 0;
    switch (op) {
    case '=': break;
    case TP_ADDEQ: bop = '+'; break;
    case TP_SUBEQ: bop = '-'; break;
    case TP_MULEQ: bop = '*'; break;
    case TP_DIVEQ: bop = '/'; break;
    case TP_MODEQ: bop = '%'; break;
    case TP_SHLEQ: bop = TP_SHL; break;
    case TP_SHREQ: bop = TP_SHR; break;
    case TP_ANDEQ: bop = '&'; break;
    case TP_OREQ: bop = '|'; break;
    case TP_XOREQ: bop = '^'; break;
    default: return l;
    }
    s->pos++;
    check_assignable(s, l);
    node *r = parse_assign(s);
    node *n = mk(s, N_ASSIGN, line);
    n->a = l; n->op = bop; n->ty = l->ty;
    if (bop) {
        node *t = mk(s, N_BINOP, line);          /* typed like l op r; the generator evaluates l once */
        *t = *make_binop(s, bop, l, r, line);
        if (t->kind == N_CONST) gl_error(s, line, "bad assignment");
        if (!convertible(&t->ty, &l->ty)) bad_operands(s, line, op_text(op), &l->ty, &r->ty);
        n->b = r; n->c = t;
    } else {
        check_convert(s, r, &l->ty, "assignment");
        n->b = r;
    }
    return n;
}

static node *parse_expr(glsl_shader *s)
{
    node *e = parse_assign(s);
    while (at_p(s, ',')) {
        int line = TOK(s)->line;
        s->pos++;
        node *r = parse_assign(s);
        node *n = mk(s, N_COMMA, line);
        n->a = e; n->b = r; n->ty = r->ty;
        e = n;
    }
    return e;
}

/* ==== declarations ======================================================= */
/* after the type: declarators "a, b[3] = ..., c;"; returns a statement list (S_DECL) */
static node *parse_declarators(glsl_shader *s, type bt, quals *q, int global, char *first_name, int first_line)
{
    node *list = NULL, **tail = &list;
    int first = 1;
    do {
        type t = bt;
        int line = first && first_name ? first_line : TOK(s)->line;
        char *name = first && first_name ? first_name : expect_ident(s);
        first = 0;
        parse_array_suffix(s, &t);
        if (t.base == B_VOID) gl_error(s, line, "'%s': variables cannot be void", name);
        int storage = global ? ST_GLOBAL : ST_LOCAL;
        if (q->storage >= 0) {
            if (!global) gl_error(s, line, "'%s': this qualifier is only allowed on global variables", name);
            storage = q->storage;
        }
        if (q->is_const) storage = ST_CONST;
        if (t.base == B_SAMPLER && storage != ST_UNIFORM) gl_error(s, line, "'%s': samplers must be uniforms", name);
        if (!s->in_prelude && (storage == ST_IN || storage == ST_OUT) && (t.base == B_BOOL || t.base == B_STRUCT)) gl_error(s, line, "'%s': this type cannot be a shader input or output", name);
        if (storage == ST_IN && s->stage == GLSL_VERTEX && t.arr) gl_error(s, line, "'%s': attribute arrays are not supported", name);
        node *init = NULL;
        if (accept_p(s, '=')) {
            if (storage == ST_IN || storage == ST_OUT) gl_error(s, line, "'%s': shader inputs and outputs cannot be initialised", name);
            init = parse_assign(s);
            if (t.arr < 0 && init->ty.arr > 0) t.arr = init->ty.arr;
            check_convert(s, init, &t, "initialiser");
        } else if (storage == ST_CONST) gl_error(s, line, "'%s': const variables need an initialiser", name);
        if (t.arr < 0) gl_error(s, line, "'%s': array size missing", name);
        sym *y = sym_add(s, name, t, storage, line);
        y->qual |= (u8)(q->qual & (Q_FLAT | Q_NOPERSP));
        if (q->location >= 0) y->location = q->location;
        if (storage == ST_CONST) {
            if (init && init->kind == N_CONST) {
                int c = ty_comps(&t) * (t.arr > 0 ? t.arr : 1);
                y->cval = ar_alloc(&s->ar, sizeof(float) * (size_t)c);
                for (int i = 0; i < c; i++) {
                    float v = init->cval[i];
                    y->cval[i] = (t.base == B_INT || t.base == B_UINT) ? (float)(s32)v : v;
                }
            } else if (global) { y->storage = ST_GLOBAL; y->qual |= Q_CONST; }
            else { y->storage = ST_LOCAL; y->qual |= Q_CONST; }
        }
        if (y->storage == ST_UNIFORM && init) {
            if (init->kind != N_CONST) gl_error(s, line, "'%s': uniform initialisers must be constant", name);
            y->init = init;
        } else if (!(storage == ST_CONST && y->cval)) {
            node *d = mk(s, S_DECL, line);
            d->sym = y; d->a = init;
            if (global) { if (init) { *s->ginit_tail = d; s->ginit_tail = &d->next; } }
            else { *tail = d; tail = &d->next; }
        }
    } while (accept_p(s, ','));
    expect_p(s, ';');
    return list;
}

static node *parse_local_decl(glsl_shader *s)
{
    quals q;
    int line = TOK(s)->line;
    parse_quals(s, &q);
    type t;
    if (!parse_type_spec(s, &t)) gl_error(s, line, "syntax error: expected a type before '%s'", tok_text(TOK(s)));
    if (at_p(s, ';')) { s->pos++; return mk(s, S_NOP, line); }       /* struct definition */
    node *l = parse_declarators(s, t, &q, 0, NULL, 0);
    node *b = mk(s, S_BLOCK, line);
    b->a = l; b->op = 1;                    /* op 1: no scope of its own */
    return b;
}

static int at_decl(glsl_shader *s)
{
    if (TOK(s)->kind != TK_IDENT) return 0;
    const char *id = TOK(s)->s;
    if (!strcmp(id, "const") || is_precision(id)) return 1;
    if (!at_type(s)) return 0;
    /* "vec3(...)" at statement start is an expression */
    type t;
    if (parse_basic_type(id, &t) && s->toks[s->pos + 1].kind == TK_PUNCT && s->toks[s->pos + 1].op == '(') return 0;
    if (!strcmp(id, "struct")) return 1;
    if (s->toks[s->pos + 1].kind == TK_PUNCT && s->toks[s->pos + 1].op == '(') return 0;
    return 1;
}

/* ==== statements ========================================================= */
static node *parse_cond(glsl_shader *s)
{
    int line = TOK(s)->line;
    node *c = parse_expr(s);
    if (!ty_is_scalar(&c->ty) || c->ty.base != B_BOOL) gl_error(s, line, "a condition must be a bool");
    return c;
}

static node *parse_stmt(glsl_shader *s)
{
    int line = TOK(s)->line;
    if (at_p(s, '{')) return parse_block(s, 1);
    if (accept_p(s, ';')) return mk(s, S_NOP, line);
    if (TOK(s)->kind == TK_IDENT) {
        const char *id = TOK(s)->s;
        if (!strcmp(id, "if")) {
            s->pos++;
            node *n = mk(s, S_IF, line);
            expect_p(s, '(');
            n->a = parse_cond(s);
            expect_p(s, ')');
            scope_push(s); n->b = parse_stmt(s); scope_pop(s);
            if (accept_id(s, "else")) { scope_push(s); n->c = parse_stmt(s); scope_pop(s); }
            return n;
        }
        if (!strcmp(id, "for")) {
            s->pos++;
            node *n = mk(s, S_FOR, line);
            expect_p(s, '(');
            scope_push(s);
            if (!accept_p(s, ';')) {
                if (at_decl(s)) n->a = parse_local_decl(s);
                else { node *e = mk(s, S_EXPR, line); e->a = parse_expr(s); n->a = e; expect_p(s, ';'); }
            }
            if (!at_p(s, ';')) n->b = parse_cond(s);
            expect_p(s, ';');
            if (!at_p(s, ')')) n->c = parse_expr(s);
            expect_p(s, ')');
            s->loop_depth++;
            n->d = parse_stmt(s);
            s->loop_depth--;
            scope_pop(s);
            return n;
        }
        if (!strcmp(id, "while")) {
            s->pos++;
            node *n = mk(s, S_WHILE, line);
            expect_p(s, '(');
            n->a = parse_cond(s);
            expect_p(s, ')');
            s->loop_depth++;
            scope_push(s); n->b = parse_stmt(s); scope_pop(s);
            s->loop_depth--;
            return n;
        }
        if (!strcmp(id, "do")) {
            s->pos++;
            node *n = mk(s, S_DO, line);
            s->loop_depth++;
            scope_push(s); n->b = parse_stmt(s); scope_pop(s);
            s->loop_depth--;
            if (!accept_id(s, "while")) gl_error(s, TOK(s)->line, "syntax error: expected 'while' after do body");
            expect_p(s, '(');
            n->a = parse_cond(s);
            expect_p(s, ')'); expect_p(s, ';');
            return n;
        }
        if (!strcmp(id, "switch")) {
            s->pos++;
            node *n = mk(s, S_SWITCH, line);
            expect_p(s, '(');
            n->a = parse_expr(s);
            if (!ty_is_scalar(&n->a->ty) || (n->a->ty.base != B_INT && n->a->ty.base != B_UINT)) gl_error(s, line, "switch needs an integer");
            expect_p(s, ')'); expect_p(s, '{');
            scope_push(s);
            s->switch_depth++;
            node **tail = &n->b;
            while (!accept_p(s, '}')) {
                node *st;
                int l2 = TOK(s)->line;
                if (accept_id(s, "case")) { st = mk(s, S_CASE, l2); st->a = parse_expr(s); (void)const_int(s, st->a); expect_p(s, ':'); }
                else if (accept_id(s, "default")) { st = mk(s, S_DEFAULT, l2); expect_p(s, ':'); }
                else st = parse_stmt(s);
                *tail = st; tail = &st->next;
            }
            s->switch_depth--;
            scope_pop(s);
            return n;
        }
        if (!strcmp(id, "break")) { s->pos++; expect_p(s, ';'); if (!s->loop_depth && !s->switch_depth) gl_error(s, line, "break outside of a loop"); return mk(s, S_BREAK, line); }
        if (!strcmp(id, "continue")) { s->pos++; expect_p(s, ';'); if (!s->loop_depth) gl_error(s, line, "continue outside of a loop"); return mk(s, S_CONT, line); }
        if (!strcmp(id, "discard")) {
            s->pos++; expect_p(s, ';');
            if (s->stage != GLSL_FRAGMENT) gl_error(s, line, "discard is only allowed in fragment shaders");
            return mk(s, S_DISCARD, line);
        }
        if (!strcmp(id, "return")) {
            s->pos++;
            node *n = mk(s, S_RETURN, line);
            if (!at_p(s, ';')) {
                n->a = parse_expr(s);
                if (s->cur_fn->ret.base == B_VOID) gl_error(s, line, "a void function cannot return a value");
                check_convert(s, n->a, &s->cur_fn->ret, "return");
            } else if (s->cur_fn->ret.base != B_VOID) gl_error(s, line, "function '%s' must return a value", s->cur_fn->name);
            expect_p(s, ';');
            return n;
        }
        if (at_decl(s)) return parse_local_decl(s);
    }
    node *n = mk(s, S_EXPR, line);
    n->a = parse_expr(s);
    expect_p(s, ';');
    return n;
}

static node *parse_block(glsl_shader *s, int new_scope)
{
    int line = TOK(s)->line;
    expect_p(s, '{');
    node *b = mk(s, S_BLOCK, line);
    node **tail = &b->a;
    if (new_scope) scope_push(s);
    while (!accept_p(s, '}')) {
        if (TOK(s)->kind == TK_EOF) gl_error(s, TOK(s)->line, "syntax error: missing '}'");
        node *st = parse_stmt(s);
        *tail = st; tail = &st->next;
    }
    if (new_scope) scope_pop(s);
    return b;
}

/* ==== functions and the translation unit ================================= */
static void parse_function(glsl_shader *s, type ret, char *name, int line)
{
    sym *params[32];
    int np = 0;
    scope_push(s);
    if (!accept_p(s, ')')) {
        if (at_id(s, "void") && s->toks[s->pos + 1].kind == TK_PUNCT && s->toks[s->pos + 1].op == ')') s->pos += 2;
        else {
            do {
                quals q;
                parse_quals(s, &q);
                type t;
                if (!parse_type_spec(s, &t)) gl_error(s, TOK(s)->line, "syntax error: expected a parameter type before '%s'", tok_text(TOK(s)));
                char pn[24];
                char *pname;
                if (TOK(s)->kind == TK_IDENT) pname = expect_ident(s);
                else { pgl_snprintf(pn, sizeof pn, "<param%d>", np); pname = pn; }
                parse_array_suffix(s, &t);
                if (np >= 32) gl_error(s, line, "too many parameters");
                int in_prel = s->in_prelude;
                s->in_prelude = 1;
                sym *y = sym_add(s, pname, t, ST_PARAM, line);
                s->in_prelude = in_prel;
                y->qual = (u8)((q.qual & (Q_IN | Q_OUT)) ? (q.qual & (Q_IN | Q_OUT)) : Q_IN);
                if (q.is_const) y->qual |= Q_CONST;
                params[np++] = y;
            } while (accept_p(s, ','));
            expect_p(s, ')');
        }
    }
    /* find or add the overload */
    func *f = NULL, **slot = NULL;
    for (int i = 0; i < s->nfuncs && !f; i++) {
        if (strcmp(s->funcs[i]->name, name)) continue;
        slot = &s->funcs[i];
        for (func *g = s->funcs[i]; g; g = g->next) {
            if (g->nparams != np) continue;
            int same = 1;
            for (int k = 0; k < np; k++) if (!ty_equal(&g->params[k]->ty, &params[k]->ty)) same = 0;
            if (same) { f = g; break; }
        }
    }
    if (!f) {
        f = ar_alloc(&s->ar, sizeof *f);
        f->name = ar_strdup(&s->ar, name); f->ret = ret; f->line = line;
        if (slot) { f->next = *slot; *slot = f; }
        else {
            if ((s->nfuncs & 31) == 0) {
                func **nf = ar_alloc(&s->ar, sizeof(func *) * (size_t)(s->nfuncs + 32));
                if (s->nfuncs) memcpy(nf, s->funcs, sizeof(func *) * (size_t)s->nfuncs);
                s->funcs = nf;
            }
            s->funcs[s->nfuncs++] = f;
        }
    } else if (!ty_equal(&f->ret, &ret)) gl_error(s, line, "function '%s' redeclared with a different return type", name);
    if (at_p(s, '{')) {
        if (f->defined) gl_error(s, line, "function '%s' is already defined", name);
        f->params = ar_alloc(&s->ar, sizeof(sym *) * (size_t)(np + 1));
        memcpy(f->params, params, sizeof(sym *) * (size_t)np);
        f->nparams = np;
        if (!strcmp(name, "main") && (np || ret.base != B_VOID)) gl_error(s, line, "main must be 'void main()'");
        s->cur_fn = f;
        f->defined = 1;                     /* recursion is caught by the generator */
        f->body = parse_block(s, 0);
        s->cur_fn = NULL;
    } else {
        expect_p(s, ';');
        if (!f->params) {
            f->params = ar_alloc(&s->ar, sizeof(sym *) * (size_t)(np + 1));
            memcpy(f->params, params, sizeof(sym *) * (size_t)np);
            f->nparams = np;
        }
    }
    scope_pop(s);
}

static void parse_external(glsl_shader *s)
{
    int line = TOK(s)->line;
    if (accept_p(s, ';')) return;
    if (at_id(s, "precision")) {
        s->pos++;
        if (TOK(s)->kind != TK_IDENT || !is_precision(TOK(s)->s)) gl_error(s, line, "syntax error in precision statement");
        s->pos++;
        type t;
        if (!parse_type_spec(s, &t)) gl_error(s, line, "syntax error in precision statement");
        expect_p(s, ';');
        return;
    }
    quals q;
    parse_quals(s, &q);
    if (q.any && at_p(s, ';')) { s->pos++; return; }                /* "layout(...) in;" */
    type t;
    if (!parse_type_spec(s, &t)) {
        /* "invariant gl_Position;", "uniform Block { ... };" */
        if (q.any && TOK(s)->kind == TK_IDENT) {
            if (s->toks[s->pos + 1].kind == TK_PUNCT && s->toks[s->pos + 1].op == '{')
                gl_error(s, line, "interface blocks (uniform blocks) are not supported yet");
            sym *y = sym_find(s, TOK(s)->s);
            if (y) { s->pos++; while (accept_p(s, ',')) expect_ident(s); expect_p(s, ';'); if (q.qual & Q_FLAT) y->qual |= Q_FLAT; return; }
        }
        gl_error(s, line, "syntax error: unexpected '%s'", tok_text(TOK(s)));
    }
    if (accept_p(s, ';')) return;                                    /* struct definition */
    int nline = TOK(s)->line;
    char *name = expect_ident(s);
    if (accept_p(s, '(')) {
        if (q.storage >= 0 && !(q.storage == ST_IN && 0)) { /* qualifiers on functions are ignored */ }
        parse_function(s, t, name, nline);
        return;
    }
    if (q.storage == ST_IN && (q.qual & Q_OUT)) gl_error(s, line, "bad qualifiers");
    q.qual &= ~(Q_IN | Q_OUT);
    parse_declarators(s, t, &q, 1, name, nline);
}

/* ==== the built-in declarations ========================================== */
static const char prelude_common[] =
    "struct gl_LightSourceParameters { vec4 ambient; vec4 diffuse; vec4 specular; vec4 position; vec4 halfVector;"
    " vec3 spotDirection; float spotExponent; float spotCutoff; float spotCosCutoff; float constantAttenuation;"
    " float linearAttenuation; float quadraticAttenuation; };\n"
    "uniform gl_LightSourceParameters gl_LightSource[8];\n"
    "struct gl_MaterialParameters { vec4 emission; vec4 ambient; vec4 diffuse; vec4 specular; float shininess; };\n"
    "uniform gl_MaterialParameters gl_FrontMaterial; uniform gl_MaterialParameters gl_BackMaterial;\n"
    "struct gl_LightModelParameters { vec4 ambient; }; uniform gl_LightModelParameters gl_LightModel;\n"
    "struct gl_LightModelProducts { vec4 sceneColor; }; uniform gl_LightModelProducts gl_FrontLightModelProduct; uniform gl_LightModelProducts gl_BackLightModelProduct;\n"
    "struct gl_LightProducts { vec4 ambient; vec4 diffuse; vec4 specular; }; uniform gl_LightProducts gl_FrontLightProduct[8]; uniform gl_LightProducts gl_BackLightProduct[8];\n"
    "uniform mat4 gl_ModelViewMatrix; uniform mat4 gl_ProjectionMatrix; uniform mat4 gl_ModelViewProjectionMatrix; uniform mat4 gl_TextureMatrix[8];\n"
    "uniform mat4 gl_ModelViewMatrixInverse; uniform mat4 gl_ProjectionMatrixInverse; uniform mat4 gl_ModelViewProjectionMatrixInverse;\n"
    "uniform mat4 gl_ModelViewMatrixTranspose; uniform mat4 gl_ProjectionMatrixTranspose; uniform mat4 gl_ModelViewProjectionMatrixTranspose;\n"
    "uniform mat4 gl_ModelViewMatrixInverseTranspose; uniform mat4 gl_ProjectionMatrixInverseTranspose; uniform mat4 gl_ModelViewProjectionMatrixInverseTranspose;\n"
    "uniform mat3 gl_NormalMatrix; uniform float gl_NormalScale;\n"
    "struct gl_DepthRangeParameters { float near; float far; float diff; }; uniform gl_DepthRangeParameters gl_DepthRange;\n"
    "uniform vec4 gl_ClipPlane[8];\n"
    "struct gl_PointParameters { float size; float sizeMin; float sizeMax; float fadeThresholdSize; float distanceConstantAttenuation;"
    " float distanceLinearAttenuation; float distanceQuadraticAttenuation; }; uniform gl_PointParameters gl_Point;\n"
    "uniform vec4 gl_TextureEnvColor[8];\n"
    "uniform vec4 gl_EyePlaneS[8]; uniform vec4 gl_EyePlaneT[8]; uniform vec4 gl_EyePlaneR[8]; uniform vec4 gl_EyePlaneQ[8];\n"
    "uniform vec4 gl_ObjectPlaneS[8]; uniform vec4 gl_ObjectPlaneT[8]; uniform vec4 gl_ObjectPlaneR[8]; uniform vec4 gl_ObjectPlaneQ[8];\n"
    "struct gl_FogParameters { vec4 color; float density; float start; float end; float scale; }; uniform gl_FogParameters gl_Fog;\n"
    "uniform float pgl_AlphaRef;\n"
    "const int gl_MaxLights = 8; const int gl_MaxClipPlanes = 8; const int gl_MaxTextureUnits = 8; const int gl_MaxTextureCoords = 8;\n"
    "const int gl_MaxVertexAttribs = 16; const int gl_MaxVertexUniformComponents = 4096; const int gl_MaxVaryingFloats = 64;\n"
    "const int gl_MaxVertexTextureImageUnits = 16; const int gl_MaxCombinedTextureImageUnits = 32; const int gl_MaxTextureImageUnits = 16;\n"
    "const int gl_MaxFragmentUniformComponents = 4096; const int gl_MaxDrawBuffers = 8; const int gl_MaxClipDistances = 8;\n";
static const char prelude_vs[] =
    "attribute vec4 gl_Vertex; attribute vec3 gl_Normal; attribute vec4 gl_Color; attribute vec4 gl_SecondaryColor;\n"
    "attribute vec4 gl_MultiTexCoord0; attribute vec4 gl_MultiTexCoord1; attribute vec4 gl_MultiTexCoord2; attribute vec4 gl_MultiTexCoord3;\n"
    "attribute vec4 gl_MultiTexCoord4; attribute vec4 gl_MultiTexCoord5; attribute vec4 gl_MultiTexCoord6; attribute vec4 gl_MultiTexCoord7;\n"
    "attribute float gl_FogCoord; attribute int gl_VertexID; attribute int gl_InstanceID;\n"
    "vec4 gl_Position; float gl_PointSize; vec4 gl_ClipVertex; float gl_ClipDistance[8];\n"
    "varying vec4 gl_FrontColor; varying vec4 gl_BackColor; varying vec4 gl_FrontSecondaryColor; varying vec4 gl_BackSecondaryColor;\n"
    "varying vec4 gl_TexCoord[8]; varying float gl_FogFragCoord;\n";
static const char prelude_fs[] =
    "varying vec4 gl_FragCoord; varying bool gl_FrontFacing; varying vec2 gl_PointCoord;\n"
    "varying vec4 gl_Color; varying vec4 gl_SecondaryColor; varying vec4 gl_TexCoord[8]; varying float gl_FogFragCoord;\n"
    "vec4 gl_FragColor; vec4 gl_FragData[8]; float gl_FragDepth;\n";

static void mark_builtins(glsl_shader *s)
{
    static const struct { const char *n; int state; } st[] = {
        { "gl_ModelViewMatrix", PGL_STATE_MV }, { "gl_ProjectionMatrix", PGL_STATE_P }, { "gl_ModelViewProjectionMatrix", PGL_STATE_MVP },
        { "gl_TextureMatrix", PGL_STATE_TEXMAT }, { "gl_ModelViewMatrixInverse", PGL_STATE_MV_INV }, { "gl_ProjectionMatrixInverse", PGL_STATE_P_INV },
        { "gl_ModelViewProjectionMatrixInverse", PGL_STATE_MVP_INV }, { "gl_ModelViewMatrixTranspose", PGL_STATE_MV_T },
        { "gl_ProjectionMatrixTranspose", PGL_STATE_P_T }, { "gl_ModelViewProjectionMatrixTranspose", PGL_STATE_MVP_T },
        { "gl_ModelViewMatrixInverseTranspose", PGL_STATE_MV_INVT }, { "gl_ProjectionMatrixInverseTranspose", PGL_STATE_P_INVT },
        { "gl_ModelViewProjectionMatrixInverseTranspose", PGL_STATE_MVP_INVT }, { "gl_NormalMatrix", PGL_STATE_NORMALMAT },
        { "gl_NormalScale", PGL_STATE_NORMALSCALE }, { "gl_LightSource", PGL_STATE_LIGHT }, { "gl_FrontMaterial", PGL_STATE_MATERIAL_F },
        { "gl_BackMaterial", PGL_STATE_MATERIAL_B }, { "gl_LightModel", PGL_STATE_LIGHTMODEL }, { "gl_FrontLightModelProduct", PGL_STATE_LMPROD_F },
        { "gl_BackLightModelProduct", PGL_STATE_LMPROD_B }, { "gl_FrontLightProduct", PGL_STATE_LPROD_F }, { "gl_BackLightProduct", PGL_STATE_LPROD_B },
        { "gl_DepthRange", PGL_STATE_DEPTHRANGE }, { "gl_ClipPlane", PGL_STATE_CLIPPLANE }, { "gl_Point", PGL_STATE_POINT },
        { "gl_TextureEnvColor", PGL_STATE_TEXENVCOLOR }, { "gl_EyePlaneS", PGL_STATE_EYEPLANE_S }, { "gl_EyePlaneT", PGL_STATE_EYEPLANE_T },
        { "gl_EyePlaneR", PGL_STATE_EYEPLANE_R }, { "gl_EyePlaneQ", PGL_STATE_EYEPLANE_Q }, { "gl_ObjectPlaneS", PGL_STATE_OBJPLANE_S },
        { "gl_ObjectPlaneT", PGL_STATE_OBJPLANE_T }, { "gl_ObjectPlaneR", PGL_STATE_OBJPLANE_R }, { "gl_ObjectPlaneQ", PGL_STATE_OBJPLANE_Q },
        { "gl_Fog", PGL_STATE_FOG }, { "pgl_AlphaRef", PGL_STATE_PRIV_ALPHAREF },
    };
    static const struct { const char *n; int bi; } bv[] = {
        { "gl_Position", BV_POSITION }, { "gl_PointSize", BV_POINTSIZE }, { "gl_ClipVertex", BV_CLIPVERTEX }, { "gl_ClipDistance", BV_CLIPDIST },
        { "gl_VertexID", BV_VERTEXID }, { "gl_InstanceID", BV_INSTANCEID }, { "gl_FragCoord", BV_FRAGCOORD }, { "gl_FrontFacing", BV_FRONTFACING },
        { "gl_PointCoord", BV_POINTCOORD }, { "gl_FragColor", BV_FRAGCOLOR }, { "gl_FragData", BV_FRAGDATA }, { "gl_FragDepth", BV_FRAGDEPTH },
    };
    for (int i = 0; i < s->ngsyms; i++) {
        sym *y = s->gsyms[i];
        y->used = 0;
        for (size_t k = 0; k < PGL_COUNT(st); k++) if (!strcmp(y->name, st[k].n)) y->state = st[k].state;
        for (size_t k = 0; k < PGL_COUNT(bv); k++) if (!strcmp(y->name, bv[k].n)) y->bi = bv[k].bi;
        if (!y->bi && !y->state) y->bi = y->storage == ST_IN && s->stage == GLSL_VERTEX ? BV_ATTR : (y->storage == ST_IN || y->storage == ST_OUT) ? BV_VARYING : BV_NONE;
        if (!y->bi && !y->state && y->storage != ST_CONST) y->bi = BV_NONE;
        if (y->bi == BV_POSITION || y->bi == BV_POINTSIZE || y->bi == BV_CLIPVERTEX || y->bi == BV_CLIPDIST || y->bi == BV_FRAGCOLOR ||
            y->bi == BV_FRAGDATA || y->bi == BV_FRAGDEPTH) y->storage = ST_BUILTIN_OUT;
        if (y->bi == BV_FRAGCOORD || y->bi == BV_FRONTFACING || y->bi == BV_POINTCOORD || y->bi == BV_VERTEXID || y->bi == BV_INSTANCEID) y->storage = ST_BUILTIN_IN;
    }
}

int parse_unit(glsl_shader *s)
{
    /* 1. the built-in declarations, as GLSL, in the global scope */
    tok *user = s->toks;
    int nuser = s->ntoks;
    size_t n1 = strlen(prelude_common), n2 = strlen(s->stage == GLSL_VERTEX ? prelude_vs : prelude_fs);
    char *pre = malloc(n1 + n2 + 1);
    memcpy(pre, prelude_common, n1);
    memcpy(pre + n1, s->stage == GLSL_VERTEX ? prelude_vs : prelude_fs, n2 + 1);
    int ver = s->version, core = s->core, es = s->es;
    s->in_prelude = 1;
    pp_run(s, pre);
    free(pre);
    s->version = ver; s->core = core; s->es = es;
    s->globals = s->cur = ar_alloc(&s->ar, sizeof(scope));
    s->ginit_tail = &s->global_inits;
    while (TOK(s)->kind != TK_EOF) parse_external(s);
    mark_builtins(s);
    s->in_prelude = 0;
    /* gl_FrontFacing: a bool expression over the float input */
    /* 2. the shader */
    s->toks = user; s->ntoks = nuser; s->pos = 0;
    while (TOK(s)->kind != TK_EOF) parse_external(s);
    /* 3. main */
    func *m = NULL;
    for (int i = 0; i < s->nfuncs; i++) if (!strcmp(s->funcs[i]->name, "main")) m = s->funcs[i];
    if (!m || !m->defined) gl_error(s, TOK(s)->line, "function main is not defined");
    for (int i = 0; i < s->nfuncs; i++)
        for (func *f = s->funcs[i]; f; f = f->next)
            if (!f->defined) { /* called but never defined is caught at generation */ }
    return 1;
}
