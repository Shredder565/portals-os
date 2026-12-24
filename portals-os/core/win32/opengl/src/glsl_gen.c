/*
 * glsl_gen.c - from the typed AST to IR (ir.h), and the linker.
 *
 * Function calls are inlined (GLSL has no recursion). Expressions produce
 * values in temporaries that are recycled per statement; variables get
 * registers of their own. While generating, registers are numbered in four
 * spaces (variables, uniform slots, constants, temporaries); the last pass
 * lays them out as the register file ir.h describes.
 *
 * glsl_link: one uniform storage for both stages (struct members and array
 * elements flattened for the API names), attribute locations, varyings
 * matched by name (gl_FrontColor/gl_BackColor -> gl_Color etc.), fragment
 * outputs.
 */
#include "glsl_int.h"

#define SP_V 0x0000
#define SP_U 0x4000
#define SP_C 0x8000
#define SP_T 0xC000
#define SP_MASK 0xC000

typedef struct { int reg; u8 swz, n; type ty; } val;

typedef struct lval {
    int reg, nregs;
    u8  comps[4], n;
    type ty;
    int dyn, dyn_count, dyn_stride; val idx;     /* array / matrix element chosen at run time */
    int vdyn; val vidx;                          /* vector component chosen at run time */
} lval;

typedef struct cg {
    glsl_shader *sh;
    glsl_program *prog;
    int stage, gen_id;
    ir_inst *code; int n, cap;
    int nv, nt, maxt;
    ir_const *consts; int nconsts, ccap;
    int line;
    /* inline stack */
    struct { func *fn; val ret; int frame; } fst[32]; int nfst;
    int depth, maxdepth;
    int uses_kill, uses_ddx, writes_depth, uses_tex;
    int stmt_start;
} cg;

static int g_gen_id;

#define ERR(c, ...) gl_error((c)->sh, (c)->line, __VA_ARGS__)

static u8 swz_n(int n) { u8 s = 0; for (int i = 0; i < 4; i++) s |= (u8)((i < n ? i : n - 1) << (i * 2)); return s; }
static u8 swz_compose(u8 outer_of, u8 inner) { u8 s = 0; for (int i = 0; i < 4; i++) s |= (u8)(SWZ(outer_of, SWZ(inner, i)) << (i * 2)); return s; }
/* v.swz then pick components sel[0..n) */
static val v_swizzle(val v, const u8 *sel, int n, int base)
{
    val r = v;
    u8 s = 0;
    for (int i = 0; i < 4; i++) s |= (u8)(SWZ(v.swz, sel[i < n ? i : n - 1]) << (i * 2));
    r.swz = s; r.n = (u8)n; r.ty = ty_make(base, n, 1);
    return r;
}
static val v_reg(int reg, type ty)
{
    val v;
    v.reg = reg; v.ty = ty; v.n = (u8)(ty.arr || ty.base == B_STRUCT || ty.cols > 1 ? 4 : ty.rows);
    v.swz = (ty.arr || ty.base == B_STRUCT || ty.cols > 1) ? SWZ_XYZW : swz_n(ty.rows);
    return v;
}
static val v_comp(val v, int c) { u8 sel[4] = { (u8)c, (u8)c, (u8)c, (u8)c }; return v_swizzle(v, sel, 1, v.ty.base); }
static val v_col(val m, int c) { type t = ty_make(m.ty.base, m.ty.rows, 1); return v_reg(m.reg + c, t); }

static int new_var(cg *c, int n) { int r = c->nv; c->nv += n; if (c->nv >= 0x3FFF) ERR(c, "shader too large (registers)"); return SP_V | r; }
static int new_tmp(cg *c, int n)
{
    int r = c->nt; c->nt += n;
    if (c->nt > c->maxt) c->maxt = c->nt;
    if (c->nt >= 0x3FFF) ERR(c, "expression too large");
    return SP_T | r;
}
static val tmp(cg *c, type ty) { return v_reg(new_tmp(c, ty_regs(&ty)), ty); }
static val tmpn(cg *c, int base, int n) { return tmp(c, ty_make(base, n, 1)); }

static int const_reg(cg *c, const float *v, int n, int dedupe)
{
    float q[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < 4; i++) q[i] = v[i < n ? i : n - 1];
    if (dedupe) for (int i = 0; i < c->nconsts; i++) if (!memcmp(c->consts[i].v, q, 16)) return SP_C | i;
    if (c->nconsts == c->ccap) { c->ccap = c->ccap ? c->ccap * 2 : 32; c->consts = realloc(c->consts, sizeof(ir_const) * (size_t)c->ccap); }
    c->consts[c->nconsts].reg = 0;
    memcpy(c->consts[c->nconsts].v, q, 16);
    if (c->nconsts >= 0x3FFF) ERR(c, "too many constants");
    return SP_C | c->nconsts++;
}
static val v_const1(cg *c, float f) { float v[4] = { f, f, f, f }; return v_reg(const_reg(c, v, 1, 1), ty_make(B_FLOAT, 1, 1)); }

static ir_inst *emit(cg *c, int op)
{
    if (c->n == c->cap) { c->cap = c->cap ? c->cap * 2 : 256; c->code = realloc(c->code, sizeof(ir_inst) * (size_t)c->cap); }
    ir_inst *i = &c->code[c->n++];
    memset(i, 0, sizeof *i);
    i->op = (u8)op;
    i->swz[0] = i->swz[1] = i->swz[2] = SWZ_XYZW;
    return i;
}
/* dst.[0..n) = op(a, b, d) */
static void op3(cg *c, int op, val dst, int n, const val *a, const val *b, const val *d)
{
    ir_inst *i = emit(c, op);
    i->dst = (u16)dst.reg; i->wmask = (u8)((1 << n) - 1);
    if (a) { i->src[0] = (u16)a->reg; i->swz[0] = a->swz; }
    if (b) { i->src[1] = (u16)b->reg; i->swz[1] = b->swz; }
    if (d) { i->src[2] = (u16)d->reg; i->swz[2] = d->swz; }
}
static val e1(cg *c, int op, int base, int n, val a) { val t = tmpn(c, base, n); op3(c, op, t, n, &a, NULL, NULL); return t; }
static val e2(cg *c, int op, int base, int n, val a, val b) { val t = tmpn(c, base, n); op3(c, op, t, n, &a, &b, NULL); return t; }
static val e3(cg *c, int op, int base, int n, val a, val b, val d) { val t = tmpn(c, base, n); op3(c, op, t, n, &a, &b, &d); return t; }
#define LAST(c) (&(c)->code[(c)->n - 1])

static val gen(cg *c, node *n);
static void gen_stmt(cg *c, node *n);
static void gen_stmts(cg *c, node *list) { for (node *s = list; s; s = s->next) gen_stmt(c, s); }

/* ---- registers of symbols ---- */
static int sym_reg(cg *c, sym *y)
{
    if (y->gen_id == c->gen_id && y->reg >= 0) return y->reg;
    switch (y->storage) {
    case ST_UNIFORM:
        if (y->slot < 0) ERR(c, "internal: uniform '%s' has no slot", y->name);
        y->reg = SP_U | y->slot;
        break;
    case ST_CONST: {
        int comps = ty_comps(&y->ty), cnt = y->ty.arr > 0 ? y->ty.arr : 1, rows = y->ty.rows, first = -1;
        for (int e = 0; e < cnt * y->ty.cols; e++) {
            int r = const_reg(c, y->cval + e * rows, rows, 0);
            if (first < 0) first = r;
        }
        (void)comps;
        y->reg = first;
        break;
    }
    default:
        y->reg = new_var(c, ty_regs(&y->ty));
        break;
    }
    y->gen_id = c->gen_id;
    return y->reg;
}

/* ---- stores ---- */
static void mov_masked(cg *c, int dreg, const u8 *comps, int n, val src, int op)
{
    ir_inst *i = emit(c, op);
    u8 s = 0, m = 0;
    for (int k = 0; k < n; k++) { m |= (u8)(1 << comps[k]); s |= (u8)(SWZ(src.swz, k) << (comps[k] * 2)); }
    i->dst = (u16)dreg; i->wmask = m; i->src[0] = (u16)src.reg; i->swz[0] = s;
}

static void resolve(cg *c, node *n, lval *l)
{
    switch (n->kind) {
    case N_VAR: {
        memset(l, 0, sizeof *l);
        if (n->sym->storage == ST_UNIFORM || n->sym->storage == ST_CONST) ERR(c, "'%s' cannot be written", n->sym->name);
        l->reg = sym_reg(c, n->sym);
        l->ty = n->ty; l->nregs = ty_regs(&n->ty);
        l->n = n->ty.rows;
        for (int i = 0; i < 4; i++) l->comps[i] = (u8)i;
        if (n->sym->bi == BV_FRAGDEPTH) c->writes_depth = 1;
        return;
    }
    case N_FIELD: {
        resolve(c, n->a, l);
        int off = 0;
        for (int i = 0; i < n->field; i++) off += ty_regs(&n->a->ty.st->f[i].ty);
        l->reg += off; l->ty = n->ty; l->nregs = ty_regs(&n->ty); l->n = n->ty.rows;
        return;
    }
    case N_INDEX: {
        resolve(c, n->a, l);
        if (n->a->ty.arr || ty_is_matrix(&n->a->ty)) {
            int er = ty_regs(&n->ty);
            if (n->b->kind == N_CONST) l->reg += (int)n->b->cval[0] * er;
            else {
                if (l->dyn) ERR(c, "writing through two run-time indexes is not supported");
                l->dyn = 1; l->idx = gen(c, n->b); l->dyn_count = n->a->ty.arr ? n->a->ty.arr : n->a->ty.cols; l->dyn_stride = er;
            }
            l->ty = n->ty; l->nregs = er; l->n = n->ty.rows;
            for (int i = 0; i < 4; i++) l->comps[i] = (u8)i;
        } else {
            if (n->b->kind == N_CONST) { l->comps[0] = l->comps[(int)n->b->cval[0]]; l->n = 1; }
            else { l->vdyn = 1; l->vidx = gen(c, n->b); }
            l->ty = n->ty;
        }
        return;
    }
    case N_SWZ: {
        resolve(c, n->a, l);
        if (l->vdyn) ERR(c, "unsupported assignment target");
        u8 nc[4];
        for (int i = 0; i < n->nswz; i++) nc[i] = l->comps[n->swz[i]];
        memcpy(l->comps, nc, (size_t)n->nswz);
        l->n = n->nswz; l->ty = n->ty;
        return;
    }
    default: ERR(c, "not an assignable expression");
    }
}

static int store(cg *c, lval *l, val src)
{
    int agg = l->ty.arr || l->ty.base == B_STRUCT || l->ty.cols > 1;
    int conv = (!agg && (l->ty.base == B_INT || l->ty.base == B_UINT) && src.ty.base == B_FLOAT) ? IR_TRUNC : IR_MOV;
    if (agg) {
        for (int k = 0; k < l->nregs; k++) {
            val s = v_reg(src.reg + k, ty_make(B_FLOAT, 4, 1));
            if (l->dyn) {
                ir_inst *i = emit(c, IR_STA);
                i->imm = l->reg + k; i->imm2 = l->dyn_count; i->imm3 = l->dyn_stride; i->wmask = 15;
                i->src[0] = (u16)l->idx.reg; i->swz[0] = l->idx.swz; i->src[1] = (u16)s.reg; i->swz[1] = s.swz;
            } else { ir_inst *i = emit(c, IR_MOV); i->dst = (u16)(l->reg + k); i->wmask = 15; i->src[0] = (u16)s.reg; }
        }
        return 0;
    }
    if (l->vdyn) {
        for (int k = 0; k < l->ty.rows + 0 && k < 4; k++) { (void)k; }
        int rows = 4;
        for (int k = 0; k < rows; k++) {
            val cnd = e2(c, IR_SEQ, B_BOOL, 1, l->vidx, v_const1(c, (float)k));
            ir_inst *i = emit(c, IR_SEL);
            i->dst = (u16)l->reg; i->wmask = (u8)(1 << l->comps[k]);
            i->src[0] = (u16)cnd.reg; i->swz[0] = swz_compose(cnd.swz, SWZ_XXXX);
            i->src[1] = (u16)src.reg; i->swz[1] = swz_compose(src.swz, SWZ_XXXX);
            i->src[2] = (u16)l->reg; i->swz[2] = SWZ_XYZW;
        }
        return 0;
    }
    if (l->dyn) {
        ir_inst *i = emit(c, IR_STA);
        u8 s = 0, m = 0;
        for (int k = 0; k < l->n; k++) { m |= (u8)(1 << l->comps[k]); s |= (u8)(SWZ(src.swz, k) << (l->comps[k] * 2)); }
        i->imm = l->reg; i->imm2 = l->dyn_count; i->imm3 = l->dyn_stride; i->wmask = m;
        i->src[0] = (u16)l->idx.reg; i->swz[0] = l->idx.swz; i->src[1] = (u16)src.reg; i->swz[1] = s;
        return 0;
    }
    /* peephole: the value was just computed into a temporary: compute it into the variable instead */
    if (c->n && conv == IR_MOV && (src.reg & SP_MASK) == SP_T && src.swz == swz_n(l->n)) {
        ir_inst *p = LAST(c);
        int ident = 1;
        for (int k = 0; k < l->n; k++) if (l->comps[k] != k) ident = 0;
        if (ident && p->dst == src.reg && p->wmask == (1 << l->n) - 1 && p->op >= IR_MOV && p->op <= IR_TXS &&
            p->op != IR_STA && p->op != IR_MATINV && p->op != IR_MATDET &&
            p->src[0] != src.reg && p->src[1] != src.reg && p->src[2] != src.reg && src.reg == (SP_T | (c->nt - 1))) {
            int single = 1;
            for (int k = 0; k < 3; k++)
                if (p->src[k] == l->reg) {            /* reading the target is fine only component by component */
                    if (p->op > IR_ISINF) single = 0;
                    for (int cc = 0; cc < l->n; cc++) if (SWZ(p->swz[k], cc) != cc) single = 0;
                }
            for (int b = c->n - 2; single && b >= c->stmt_start; b--)
                if (c->code[b].op < IR_IF && c->code[b].op != IR_STA && c->code[b].dst == src.reg) { single = 0; break; }
            if (single) { p->dst = (u16)l->reg; return 1; }
        }
    }
    mov_masked(c, l->reg, l->comps, l->n, src, conv);
    return 0;
}

static void assign_var(cg *c, int reg, type ty, val src)
{
    lval l;
    memset(&l, 0, sizeof l);
    l.reg = reg; l.ty = ty; l.nregs = ty_regs(&ty); l.n = ty.rows;
    for (int i = 0; i < 4; i++) l.comps[i] = (u8)i;
    store(c, &l, src);
}

/* ---- expressions ---- */
static int cmp_op(int op)
{
    switch (op) { case '<': return IR_SLT; case '>': return IR_SGT; case TP_LE: return IR_SLE; case TP_GE: return IR_SGE; }
    return IR_SEQ;
}

/* (register offset, components) of every register of a type */
static int flatten_regs(const type *t, u8 *ncomp, int max)
{
    int n = 0, cnt = t->arr > 0 ? t->arr : 1;
    for (int e = 0; e < cnt; e++) {
        if (t->base == B_STRUCT) for (int f = 0; f < t->st->nf; f++) n += flatten_regs(&t->st->f[f].ty, ncomp ? ncomp + n : NULL, max - n);
        else for (int k = 0; k < t->cols; k++) { if (ncomp && n < max) ncomp[n] = t->rows; n++; }
    }
    return n;
}

static val gen_dot(cg *c, val a, val b, int n)
{
    if (n == 1) return e2(c, IR_MUL, B_FLOAT, 1, a, b);
    return e2(c, IR_DP2 + n - 2, B_FLOAT, 1, a, b);
}

static val gen_mat_vec(cg *c, val m, val v)        /* m * v */
{
    int rows = m.ty.rows, cols = m.ty.cols;
    val r = tmpn(c, B_FLOAT, rows);
    for (int k = 0; k < cols; k++) {
        val col = v_col(m, k), vk = v_comp(v, k);
        if (k == 0) op3(c, IR_MUL, r, rows, &col, &vk, NULL);
        else op3(c, IR_MAD, r, rows, &col, &vk, &r);
    }
    return r;
}

static val gen_binop(cg *c, int op, val a, val b, type rt, int line)
{
    (void)line;
    const type *ta = &a.ty, *tb = &b.ty;
    int ma = ta->cols > 1, mb = tb->cols > 1;
    int isint = (ta->base == B_INT || ta->base == B_UINT) && (tb->base == B_INT || tb->base == B_UINT);
    if (op == TP_EQ || op == TP_NE) {
        val r;
        if (ty_is_scalar(ta) && ty_is_scalar(tb)) return e2(c, op == TP_EQ ? IR_SEQ : IR_SNE, B_BOOL, 1, a, b);
        u8 nc[256];
        int nr = flatten_regs(ta, nc, 256);
        if (nr > 256) ERR(c, "comparison of a value that is too large");
        r = tmpn(c, B_BOOL, 1);
        for (int k = 0; k < nr; k++) {
            val x = (ma || ta->arr || ta->base == B_STRUCT) ? v_reg(a.reg + k, ty_make(B_FLOAT, nc[k], 1)) : a;
            val y = (mb || tb->arr || tb->base == B_STRUCT) ? v_reg(b.reg + k, ty_make(B_FLOAT, nc[k], 1)) : b;
            val q = nc[k] == 1 ? e2(c, IR_SEQ, B_BOOL, 1, x, y) : e2(c, IR_EQ2 + nc[k] - 2, B_BOOL, 1, x, y);
            if (k == 0) op3(c, IR_MOV, r, 1, &q, NULL, NULL); else op3(c, IR_AND, r, 1, &r, &q, NULL);
        }
        if (op == TP_NE) op3(c, IR_NOT, r, 1, &r, NULL, NULL);
        return r;
    }
    if (op == '*' && ma && mb) {
        val r = tmp(c, rt);
        for (int j = 0; j < tb->cols; j++) {
            val col = gen_mat_vec(c, a, v_col(b, j));
            val d = v_col(r, j);
            op3(c, IR_MOV, d, rt.rows, &col, NULL, NULL);
        }
        return r;
    }
    if (op == '*' && ma && ty_is_vector(tb)) return gen_mat_vec(c, a, b);
    if (op == '*' && ty_is_vector(ta) && mb) {
        val r = tmpn(c, B_FLOAT, tb->cols);
        for (int j = 0; j < tb->cols; j++) {
            val col = v_col(b, j);
            ir_inst *i = emit(c, IR_DP2 + tb->rows - 2);
            i->dst = (u16)r.reg; i->wmask = (u8)(1 << j);
            i->src[0] = (u16)a.reg; i->swz[0] = a.swz; i->src[1] = (u16)col.reg; i->swz[1] = col.swz;
        }
        return r;
    }
    int irop, neg = 0;
    switch (op) {
    case '+': irop = IR_ADD; break;
    case '-': irop = IR_ADD; neg = 1; break;
    case '*': irop = IR_MUL; break;
    case '/': irop = isint ? IR_IDIV : IR_DIV; break;
    case '%': irop = IR_IMOD; break;
    case '&': irop = IR_BAND; break;
    case '|': irop = IR_BOR; break;
    case '^': irop = IR_BXOR; break;
    case TP_SHL: irop = IR_SHL; break;
    case TP_SHR: irop = IR_SHR; break;
    case TP_ANDAND: irop = IR_AND; break;
    case TP_OROR: irop = IR_OR; break;
    case TP_XORXOR: irop = IR_XOR; break;
    default: irop = cmp_op(op); break;
    }
    if (ma || mb) {                       /* matrix (+,-,/) matrix or scalar, per column */
        val r = tmp(c, rt);
        for (int j = 0; j < rt.cols; j++) {
            val x = ma ? v_col(a, j) : a, y = mb ? v_col(b, j) : b, d = v_col(r, j);
            op3(c, irop, d, rt.rows, &x, &y, NULL);
            if (neg) LAST(c)->mod |= MOD_NEG(1);
        }
        return r;
    }
    val r = e2(c, irop, rt.base, rt.rows, a, b);
    if (neg) LAST(c)->mod |= MOD_NEG(1);
    return r;
}

static int sampler_slot(cg *c, node *n)
{
    if (n->kind == N_VAR) {
        if (n->sym->storage == ST_PARAM) { if (n->sym->samp_slot < 0) ERR(c, "sampler parameter is not bound"); return n->sym->samp_slot; }
        return sym_reg(c, n->sym) & 0x3FFF;
    }
    if (n->kind == N_INDEX && n->b->kind == N_CONST) return sampler_slot(c, n->a) + (int)n->b->cval[0];
    if (n->kind == N_FIELD) {
        int off = 0;
        for (int i = 0; i < n->field; i++) off += ty_regs(&n->a->ty.st->f[i].ty);
        return sampler_slot(c, n->a) + off;
    }
    ERR(c, "a sampler must be a uniform (arrays of samplers need a constant index)");
}

static val gen_builtin(cg *c, node *n)
{
    val a[4];
    node *an[4] = { 0 };
    int na = 0;
    for (node *x = n->a; x && na < 4; x = x->next) { an[na] = x; if (!(n->op == BF_TEX && na == 0)) a[na] = gen(c, x); na++; }
    int rn = n->ty.rows, rb = n->ty.base;
    static const u8 simple[BF_COUNT] = {
        [BF_SIN] = IR_SIN, [BF_COS] = IR_COS, [BF_TAN] = IR_TAN, [BF_ASIN] = IR_ASIN, [BF_ACOS] = IR_ACOS, [BF_EXP] = IR_EXP, [BF_LOG] = IR_LOG,
        [BF_EXP2] = IR_EXP2, [BF_LOG2] = IR_LOG2, [BF_SQRT] = IR_SQRT, [BF_INVSQRT] = IR_RSQ, [BF_SIGN] = IR_SIGN, [BF_FLOOR] = IR_FLOOR,
        [BF_CEIL] = IR_CEIL, [BF_FRACT] = IR_FRACT, [BF_TRUNC] = IR_TRUNC, [BF_ROUND] = IR_ROUND, [BF_ROUNDEVEN] = IR_ROUNDEVEN,
        [BF_ISNAN] = IR_ISNAN, [BF_ISINF] = IR_ISINF, [BF_NOT] = IR_NOT, [BF_DFDX] = IR_DDX, [BF_DFDY] = IR_DDY,
    };
    static const u8 simple2[BF_COUNT] = {
        [BF_POW] = IR_POW, [BF_MOD] = IR_MOD, [BF_MIN] = IR_MIN, [BF_MAX] = IR_MAX, [BF_STEP] = IR_STEP,
        [BF_LT] = IR_SLT, [BF_LE] = IR_SLE, [BF_GT] = IR_SGT, [BF_GE] = IR_SGE, [BF_EQ] = IR_SEQ, [BF_NE] = IR_SNE,
    };
    if (n->op == BF_DFDX || n->op == BF_DFDY || n->op == BF_FWIDTH) c->uses_ddx = 1;
    if (simple[n->op]) return e1(c, simple[n->op], rb, rn, a[0]);
    if (simple2[n->op]) return e2(c, simple2[n->op], rb, rn, a[0], a[1]);
    switch (n->op) {
    case BF_RADIANS: return e2(c, IR_MUL, rb, rn, a[0], v_const1(c, 0.017453292519943295f));
    case BF_DEGREES: return e2(c, IR_MUL, rb, rn, a[0], v_const1(c, 57.29577951308232f));
    case BF_ATAN: return na == 2 ? e2(c, IR_ATAN2, rb, rn, a[0], a[1]) : e1(c, IR_ATAN, rb, rn, a[0]);
    case BF_SINH: case BF_COSH: case BF_TANH: {
        val p = e1(c, IR_EXP, rb, rn, a[0]);
        val q = tmpn(c, rb, rn);
        op3(c, IR_EXP, q, rn, &a[0], NULL, NULL); LAST(c)->mod |= MOD_NEG(0);
        val s = e2(c, IR_ADD, rb, rn, p, q);
        val d = tmpn(c, rb, rn);
        op3(c, IR_ADD, d, rn, &p, &q, NULL); LAST(c)->mod |= MOD_NEG(1);
        if (n->op == BF_TANH) return e2(c, IR_DIV, rb, rn, d, s);
        return e2(c, IR_MUL, rb, rn, n->op == BF_SINH ? d : s, v_const1(c, 0.5f));
    }
    case BF_ABS: { val r = e1(c, IR_MOV, rb, rn, a[0]); LAST(c)->mod |= MOD_ABS(0); return r; }
    case BF_CLAMP: return e3(c, IR_CLAMP, rb, rn, a[0], a[1], a[2]);
    case BF_FMA: return e3(c, IR_MAD, rb, rn, a[0], a[1], a[2]);
    case BF_MIX:
        if (an[2]->ty.base == B_BOOL) return e3(c, IR_SEL, rb, rn, a[2], a[1], a[0]);
        return e3(c, IR_LRP, rb, rn, a[2], a[1], a[0]);
    case BF_SMOOTHSTEP: return e3(c, IR_SSTEP, rb, rn, a[0], a[1], a[2]);
    case BF_LENGTH: {
        int k = an[0]->ty.rows;
        if (k == 1) { val r = e1(c, IR_MOV, rb, 1, a[0]); LAST(c)->mod |= MOD_ABS(0); return r; }
        return e1(c, IR_SQRT, rb, 1, gen_dot(c, a[0], a[0], k));
    }
    case BF_DISTANCE: {
        int k = an[0]->ty.rows;
        val d = tmpn(c, B_FLOAT, k);
        op3(c, IR_ADD, d, k, &a[0], &a[1], NULL); LAST(c)->mod |= MOD_NEG(1);
        if (k == 1) { val r = e1(c, IR_MOV, rb, 1, d); LAST(c)->mod |= MOD_ABS(0); return r; }
        return e1(c, IR_SQRT, rb, 1, gen_dot(c, d, d, k));
    }
    case BF_DOT: return gen_dot(c, a[0], a[1], an[0]->ty.rows);
    case BF_CROSS: {
        static const u8 yzx[4] = { 1, 2, 0, 0 }, zxy[4] = { 2, 0, 1, 1 };
        val t1 = e2(c, IR_MUL, B_FLOAT, 3, v_swizzle(a[0], zxy, 3, B_FLOAT), v_swizzle(a[1], yzx, 3, B_FLOAT));
        val r = e3(c, IR_MAD, B_FLOAT, 3, v_swizzle(a[0], yzx, 3, B_FLOAT), v_swizzle(a[1], zxy, 3, B_FLOAT), t1);
        LAST(c)->mod |= MOD_NEG(2);
        return r;
    }
    case BF_NORMALIZE: {
        if (rn == 1) return e1(c, IR_SIGN, rb, 1, a[0]);
        val d = gen_dot(c, a[0], a[0], rn);
        val q = e1(c, IR_RSQ, B_FLOAT, 1, d);
        return e2(c, IR_MUL, rb, rn, a[0], q);
    }
    case BF_FACEFORWARD: {
        val d = gen_dot(c, a[2], a[1], rn);
        val cnd = e2(c, IR_SLT, B_BOOL, 1, d, v_const1(c, 0));
        val r = e3(c, IR_SEL, rb, rn, cnd, a[0], a[0]);
        LAST(c)->mod |= MOD_NEG(2);
        return r;
    }
    case BF_REFLECT: {
        val d = gen_dot(c, a[1], a[0], rn);
        val d2 = e2(c, IR_MUL, B_FLOAT, 1, d, v_const1(c, -2.0f));
        return e3(c, IR_MAD, rb, rn, a[1], d2, a[0]);
    }
    case BF_REFRACT: {
        val d = gen_dot(c, a[1], a[0], rn);
        val one = v_const1(c, 1.0f);
        val dd = tmpn(c, B_FLOAT, 1);
        op3(c, IR_MAD, dd, 1, &d, &d, &one); LAST(c)->mod |= MOD_NEG(0);            /* 1 - d*d */
        val ee = e2(c, IR_MUL, B_FLOAT, 1, a[2], a[2]);
        val k = tmpn(c, B_FLOAT, 1);
        op3(c, IR_MAD, k, 1, &ee, &dd, &one); LAST(c)->mod |= MOD_NEG(0);           /* 1 - eta^2 (1 - d^2) */
        val sq = e1(c, IR_SQRT, B_FLOAT, 1, k); LAST(c)->mod |= MOD_ABS(0);
        val f = e3(c, IR_MAD, B_FLOAT, 1, a[2], d, sq);                              /* eta*d + sqrt(k) */
        val ei = e2(c, IR_MUL, rb, rn, a[0], a[2]);
        val r = tmpn(c, rb, rn);
        op3(c, IR_MAD, r, rn, &a[1], &f, &ei); LAST(c)->mod |= MOD_NEG(0);
        val neg = e2(c, IR_SLT, B_BOOL, 1, k, v_const1(c, 0));
        return e3(c, IR_SEL, rb, rn, neg, v_const1(c, 0), r);
    }
    case BF_MATCOMPMULT: {
        val r = tmp(c, n->ty);
        for (int j = 0; j < n->ty.cols; j++) { val x = v_col(a[0], j), y = v_col(a[1], j), d = v_col(r, j); op3(c, IR_MUL, d, n->ty.rows, &x, &y, NULL); }
        return r;
    }
    case BF_TRANSPOSE: {
        val r = tmp(c, n->ty);
        for (int j = 0; j < n->ty.cols; j++)
            for (int i = 0; i < n->ty.rows; i++) {
                ir_inst *q = emit(c, IR_MOV);
                q->dst = (u16)(r.reg + j); q->wmask = (u8)(1 << i); q->src[0] = (u16)(a[0].reg + i); q->swz[0] = (u8)(j * 0x55);
            }
        return r;
    }
    case BF_OUTERPRODUCT: {
        val r = tmp(c, n->ty);
        for (int j = 0; j < n->ty.cols; j++) { val d = v_col(r, j), y = v_comp(a[1], j); op3(c, IR_MUL, d, n->ty.rows, &a[0], &y, NULL); }
        return r;
    }
    case BF_DETERMINANT: case BF_INVERSE: {
        val r = tmp(c, n->ty);
        ir_inst *q = emit(c, n->op == BF_INVERSE ? IR_MATINV : IR_MATDET);
        q->dst = (u16)r.reg; q->wmask = 15; q->src[0] = (u16)a[0].reg; q->imm = an[0]->ty.cols;
        return r;
    }
    case BF_ANY: return e1(c, IR_ANY2 + an[0]->ty.rows - 2, B_BOOL, 1, a[0]);
    case BF_ALL: return e1(c, IR_ALL2 + an[0]->ty.rows - 2, B_BOOL, 1, a[0]);
    case BF_FWIDTH: {
        val x = e1(c, IR_DDX, rb, rn, a[0]), y = e1(c, IR_DDY, rb, rn, a[0]);
        val r = e2(c, IR_ADD, rb, rn, x, y);
        LAST(c)->mod |= MOD_ABS(0) | MOD_ABS(1);
        return r;
    }
    case BF_FTRANSFORM: {
        sym *m = NULL, *v = NULL;
        for (int i = 0; i < c->sh->ngsyms; i++) {
            if (!strcmp(c->sh->gsyms[i]->name, "gl_ModelViewProjectionMatrix")) m = c->sh->gsyms[i];
            if (!strcmp(c->sh->gsyms[i]->name, "gl_Vertex")) v = c->sh->gsyms[i];
        }
        return gen_mat_vec(c, v_reg(sym_reg(c, m), m->ty), v_reg(sym_reg(c, v), v->ty));
    }
    case BF_TEX: {
        int fl = n->field, slot = sampler_slot(c, an[0]);
        int tgt = an[0]->ty.samp & 15, shadow = an[0]->ty.samp & PGL_TEX_SHADOW;
        c->uses_tex = 1;
        val r = tmpn(c, B_FLOAT, 4);
        ir_inst *q;
        if (fl & 32) {                                  /* textureSize */
            val lod = na > 1 ? a[1] : v_const1(c, 0);
            q = emit(c, IR_TXS);
            q->src[0] = (u16)lod.reg; q->swz[0] = lod.swz;
        } else if (fl & 16) {                           /* texelFetch */
            val lod = na > 2 ? a[2] : v_const1(c, 0);
            q = emit(c, IR_TXF);
            q->src[0] = (u16)a[1].reg; q->swz[0] = a[1].swz; q->src[1] = (u16)lod.reg; q->swz[1] = lod.swz;
        } else {
            val co = a[1];
            static const int dims[] = { 1, 2, 3, 3, 2, 3 };
            int need = dims[tgt] + (shadow ? 1 : 0);
            if (shadow && tgt == PGL_TEX_1D) need = 3;
            if (fl & 1) {                               /* projective: divide by the last component */
                int last = an[1]->ty.rows - 1;
                val inv = e1(c, IR_RCP, B_FLOAT, 1, v_comp(co, last));
                co = e2(c, IR_MUL, B_FLOAT, need, co, inv);
            }
            if (fl & 8) {
                q = emit(c, IR_TXD);
                q->src[1] = (u16)a[2].reg; q->swz[1] = a[2].swz; q->src[2] = (u16)a[3].reg; q->swz[2] = a[3].swz;
            } else if (fl & 2) { q = emit(c, IR_TXL); q->src[1] = (u16)a[2].reg; q->swz[1] = a[2].swz; }
            else if (na > 2) { q = emit(c, IR_TXB); q->src[1] = (u16)a[2].reg; q->swz[1] = a[2].swz; }
            else q = emit(c, IR_TEX);
            q->src[0] = (u16)co.reg; q->swz[0] = co.swz;
            if (!(fl & (8 | 2)) && c->stage == GLSL_FRAGMENT) c->uses_ddx = 1;
        }
        q->dst = (u16)r.reg; q->wmask = 15; q->imm = slot; q->imm2 = tgt | shadow;
        if (n->ty.rows == 1) return v_comp(r, 0);
        if (n->ty.base == B_INT) { static const u8 id[4] = { 0, 1, 2, 3 }; return v_swizzle(r, id, n->ty.rows, B_INT); }
        return r;
    }
    }
    ERR(c, "internal: built-in function %d not implemented", n->op);
}

static val gen_ctor(cg *c, node *n)
{
    type t = n->ty;
    if (t.arr || t.base == B_STRUCT) {
        val r = tmp(c, t);
        int off = 0, k = 0;
        for (node *a = n->a; a; a = a->next, k++) {
            val v = gen(c, a);
            type et = t.arr ? ty_elem(&t) : t.st->f[k].ty;
            assign_var(c, r.reg + off, et, v);
            off += ty_regs(&et);
        }
        return r;
    }
    int nargs = 0;
    for (node *a = n->a; a; a = a->next) nargs++;
    node *a0 = n->a;
    int conv = IR_MOV;
    if (t.cols == 1 && nargs == 1 && ty_is_scalar(&a0->ty)) {
        val v = gen(c, a0);
        if ((t.base == B_INT || t.base == B_UINT) && a0->ty.base == B_FLOAT) return e1(c, IR_TRUNC, t.base, t.rows, v);
        if (t.base == B_BOOL && a0->ty.base != B_BOOL) return e2(c, IR_SNE, B_BOOL, t.rows, v, v_const1(c, 0));
        if (t.rows == 1) { v.ty = t; return v; }
        return e1(c, IR_MOV, t.base, t.rows, v);
    }
    if (t.cols > 1 && nargs == 1 && ty_is_scalar(&a0->ty)) {         /* diagonal */
        val v = gen(c, a0), r = tmp(c, t), z = v_const1(c, 0);
        for (int j = 0; j < t.cols; j++) {
            val d = v_col(r, j);
            op3(c, IR_MOV, d, t.rows, &z, NULL, NULL);
            if (j < t.rows) { u8 cc[1] = { (u8)j }; mov_masked(c, d.reg, cc, 1, v, IR_MOV); }
        }
        return r;
    }
    if (t.cols > 1 && nargs == 1 && ty_is_matrix(&a0->ty)) {         /* matrix from matrix */
        val v = gen(c, a0), r = tmp(c, t);
        for (int j = 0; j < t.cols; j++) {
            float idv[4] = { j == 0, j == 1, j == 2, j == 3 };
            val d = v_col(r, j), id = v_reg(const_reg(c, idv, 4, 1), ty_make(B_FLOAT, 4, 1));
            op3(c, IR_MOV, d, t.rows, &id, NULL, NULL);
            if (j < a0->ty.cols) { val s = v_col(v, j); op3(c, IR_MOV, d, PGL_MIN(t.rows, a0->ty.rows), &s, NULL, NULL); }
        }
        return r;
    }
    /* general: components in order */
    struct { int reg; u8 comp; u8 base; } src[16];
    int ns = 0, need = ty_comps(&t);
    for (node *a = n->a; a && ns < need; a = a->next) {
        val v = gen(c, a);
        if (a->ty.cols > 1) {
            for (int j = 0; j < a->ty.cols; j++) for (int i = 0; i < a->ty.rows && ns < need; i++) { src[ns].reg = v.reg + j; src[ns].comp = (u8)i; src[ns].base = a->ty.base; ns++; }
        } else for (int i = 0; i < a->ty.rows && ns < need; i++) { src[ns].reg = v.reg; src[ns].comp = (u8)SWZ(v.swz, i); src[ns].base = a->ty.base; ns++; }
    }
    val r = tmp(c, t);
    for (int j = 0; j < t.cols; j++) {
        u8 done = 0;
        for (int i = 0; i < t.rows; i++) {
            if (done & (1 << i)) continue;
            int s0 = j * t.rows + i;
            conv = ((t.base == B_INT || t.base == B_UINT) && src[s0].base == B_FLOAT) ? IR_TRUNC : (t.base == B_BOOL && src[s0].base != B_BOOL) ? IR_SNE : IR_MOV;
            ir_inst *q = emit(c, conv);
            u8 m = 0, sw = 0;
            for (int k = i; k < t.rows; k++) {
                int sk = j * t.rows + k;
                int cv = ((t.base == B_INT || t.base == B_UINT) && src[sk].base == B_FLOAT) ? IR_TRUNC : (t.base == B_BOOL && src[sk].base != B_BOOL) ? IR_SNE : IR_MOV;
                if (src[sk].reg != src[s0].reg || cv != conv) continue;
                m |= (u8)(1 << k); sw |= (u8)(src[sk].comp << (k * 2));
            }
            done |= m;
            q->dst = (u16)(r.reg + j); q->wmask = m; q->src[0] = (u16)src[s0].reg; q->swz[0] = sw;
            if (conv == IR_SNE) { val z = v_const1(c, 0); q = LAST(c); q->src[1] = (u16)z.reg; q->swz[1] = z.swz; }
        }
    }
    return r;
}

static int has_inner_return(node *body)
{
    /* a return anywhere but as the last statement of the function body */
    int inner = 0;
    node *stack[256];
    int sp = 0;
    node *last = NULL;
    for (node *s = body->a; s; s = s->next) last = s;
    for (node *s = body->a; s; s = s->next) {
        stack[sp++ % 256] = s;
        while (sp) {
            node *x = stack[--sp];
            if (!x) continue;
            if (x->kind == S_RETURN && x != last) inner = 1;
            if (x->kind == S_BLOCK || x->kind == S_SWITCH) for (node *y = x->kind == S_BLOCK ? x->a : x->b; y && sp < 250; y = y->next) stack[sp++] = y;
            if (x->kind == S_IF) { if (sp < 250) { stack[sp++] = x->b; stack[sp++] = x->c; } }
            if (x->kind == S_FOR) { if (sp < 250) stack[sp++] = x->d; }
            if (x->kind == S_WHILE || x->kind == S_DO) { if (sp < 250) stack[sp++] = x->b; }
        }
    }
    return inner;
}

static val gen_call(cg *c, node *n)
{
    func *f = n->fn;
    if (!f->defined || !f->body) ERR(c, "function '%s' is declared but not defined", f->name);
    if (f->inlining) ERR(c, "recursion is not allowed (function '%s')", f->name);
    if (c->nfst >= 31) ERR(c, "calls nested too deeply");
    /* arguments in */
    lval outs[32];
    int k = 0;
    val argv[32];
    for (node *a = n->a; a; a = a->next, k++) {
        sym *p = f->params[k];
        if (p->ty.base == B_SAMPLER) { argv[k].reg = sampler_slot(c, a); continue; }
        if (p->qual & Q_IN) argv[k] = gen(c, a);
    }
    k = 0;
    for (node *a = n->a; a; a = a->next, k++) {
        sym *p = f->params[k];
        if (p->ty.base == B_SAMPLER) { p->samp_slot = argv[k].reg; p->gen_id = c->gen_id; continue; }
        int reg = new_var(c, ty_regs(&p->ty));
        if (p->qual & Q_IN) assign_var(c, reg, p->ty, argv[k]);
        p->reg = reg; p->gen_id = c->gen_id;
    }
    val ret;
    memset(&ret, 0, sizeof ret);
    if (f->ret.base != B_VOID) ret = v_reg(new_var(c, ty_regs(&f->ret)), f->ret);
    int frame = has_inner_return(f->body);
    c->fst[c->nfst].fn = f; c->fst[c->nfst].ret = ret; c->fst[c->nfst].frame = frame;
    c->nfst++;
    f->inlining = 1;
    int start = 0;
    if (frame) { start = c->n; emit(c, IR_FUNC); }
    int save_nt = c->nt;
    gen_stmts(c, f->body->a);
    c->nt = save_nt;
    if (frame) { ir_inst *e = emit(c, IR_ENDFUNC); e->imm = start; c->code[start].imm = c->n - 1; }
    f->inlining = 0;
    c->nfst--;
    /* out parameters */
    k = 0;
    for (node *a = n->a; a; a = a->next, k++) {
        sym *p = f->params[k];
        if (p->ty.base == B_SAMPLER || !(p->qual & Q_OUT)) continue;
        resolve(c, a, &outs[k]);
        store(c, &outs[k], v_reg(p->reg, p->ty));
    }
    return ret;
}

static val gen_index(cg *c, node *n)
{
    val b = gen(c, n->a);
    const type *bt = &n->a->ty;
    if (bt->arr || bt->cols > 1) {
        int er = ty_regs(&n->ty);
        if (n->b->kind == N_CONST) return v_reg(b.reg + (int)n->b->cval[0] * er, n->ty);
        val idx = gen(c, n->b);
        val r = tmp(c, n->ty);
        int uni = (b.reg & SP_MASK) == SP_U;
        for (int k = 0; k < er; k++) {
            ir_inst *q = emit(c, uni ? IR_LDU : IR_LDA);
            q->dst = (u16)(r.reg + k); q->wmask = 15;
            q->src[0] = (u16)idx.reg; q->swz[0] = idx.swz;
            q->imm = uni ? ((b.reg & 0x3FFF) + k) : (b.reg + k);
            q->imm2 = bt->arr ? bt->arr : bt->cols; q->imm3 = er;
        }
        return r;
    }
    /* vector component */
    if (n->b->kind == N_CONST) return v_comp(b, (int)n->b->cval[0]);
    val idx = gen(c, n->b);
    val r = tmpn(c, n->ty.base, 1);
    for (int k = 0; k < bt->rows; k++) {
        val ck = v_comp(b, k);
        if (k == 0) { op3(c, IR_MOV, r, 1, &ck, NULL, NULL); continue; }
        val cnd = e2(c, IR_SGE, B_BOOL, 1, idx, v_const1(c, (float)k));
        op3(c, IR_SEL, r, 1, &cnd, &ck, &r);
    }
    return r;
}

static val gen(cg *c, node *n)
{
    c->line = n->line;
    switch (n->kind) {
    case N_CONST: {
        if (n->ty.arr || n->ty.cols > 1) {
            int cnt = (n->ty.arr > 0 ? n->ty.arr : 1) * n->ty.cols, first = -1;
            for (int e = 0; e < cnt; e++) { int r = const_reg(c, n->cval + e * n->ty.rows, n->ty.rows, 0); if (first < 0) first = r; }
            return v_reg(first, n->ty);
        }
        return v_reg(const_reg(c, n->cval, n->ty.rows, 1), n->ty);
    }
    case N_VAR: {
        sym *y = n->sym;
        if (y->ty.base == B_SAMPLER) ERR(c, "a sampler can only be used as a texture function argument");
        if ((y->storage == ST_LOCAL || y->storage == ST_PARAM) && (y->gen_id != c->gen_id || y->reg < 0)) ERR(c, "internal: '%s' used before its declaration", y->name);
        return v_reg(sym_reg(c, y), y->ty);
    }
    case N_SWZ: { val a = gen(c, n->a); return v_swizzle(a, n->swz, n->nswz, n->ty.base); }
    case N_FIELD: {
        val a = gen(c, n->a);
        int off = 0;
        for (int i = 0; i < n->field; i++) off += ty_regs(&n->a->ty.st->f[i].ty);
        return v_reg(a.reg + off, n->ty);
    }
    case N_INDEX: return gen_index(c, n);
    case N_CALL: return gen_call(c, n);
    case N_BUILTIN: return gen_builtin(c, n);
    case N_CTOR: return gen_ctor(c, n);
    case N_UNOP: {
        val a = gen(c, n->a);
        if (n->op == '+') return a;
        if (n->op == '!') return e1(c, IR_NOT, B_BOOL, 1, a);
        if (n->op == '~') return e1(c, IR_BNOT, n->ty.base, n->ty.rows, a);
        if (n->ty.cols > 1) {
            val r = tmp(c, n->ty);
            for (int j = 0; j < n->ty.cols; j++) { val s = v_col(a, j), d = v_col(r, j); op3(c, IR_MOV, d, n->ty.rows, &s, NULL, NULL); LAST(c)->mod |= MOD_NEG(0); }
            return r;
        }
        val r = e1(c, IR_MOV, n->ty.base, n->ty.rows, a);
        LAST(c)->mod |= MOD_NEG(0);
        return r;
    }
    case N_BINOP: { val a = gen(c, n->a); val b = gen(c, n->b); return gen_binop(c, n->op, a, b, n->ty, n->line); }
    case N_ASSIGN: {
        val v;
        if (n->op) { val a = gen(c, n->a); val b = gen(c, n->b); v = gen_binop(c, n->op, a, b, n->c->ty, n->line); }
        else v = gen(c, n->b);
        lval l;
        resolve(c, n->a, &l);
        if (store(c, &l, v) || n->a->kind == N_VAR) return v_reg(l.reg, n->ty);
        return v;
    }
    case N_PREINC: case N_PREDEC: case N_POSTINC: case N_POSTDEC: {
        val a = gen(c, n->a), old = a;
        int post = n->kind == N_POSTINC || n->kind == N_POSTDEC, dec = n->kind == N_PREDEC || n->kind == N_POSTDEC;
        int cols = n->ty.cols;
        if (post) {
            old = tmp(c, n->ty);
            for (int j = 0; j < cols; j++) { val s = cols > 1 ? v_col(a, j) : a, d = cols > 1 ? v_col(old, j) : old; op3(c, IR_MOV, d, n->ty.rows, &s, NULL, NULL); }
        }
        val one = v_const1(c, dec ? -1.0f : 1.0f);
        val nv = tmp(c, n->ty);
        for (int j = 0; j < cols; j++) { val s = cols > 1 ? v_col(a, j) : a, d = cols > 1 ? v_col(nv, j) : nv; op3(c, IR_ADD, d, n->ty.rows, &s, &one, NULL); }
        lval l;
        resolve(c, n->a, &l);
        if (store(c, &l, nv) && !post) return v_reg(l.reg, n->ty);
        return post ? old : nv;
    }
    case N_TERN: {
        val cnd = gen(c, n->a), x = gen(c, n->b), y = gen(c, n->c);
        val r = tmp(c, n->ty);
        int nr = ty_regs(&n->ty), agg = n->ty.arr || n->ty.base == B_STRUCT || n->ty.cols > 1;
        for (int k = 0; k < nr; k++) {
            val xs = agg ? v_reg(x.reg + k, ty_make(B_FLOAT, 4, 1)) : x, ys = agg ? v_reg(y.reg + k, ty_make(B_FLOAT, 4, 1)) : y;
            val d = v_reg(r.reg + k, ty_make(B_FLOAT, 4, 1));
            op3(c, IR_SEL, d, agg ? 4 : n->ty.rows, &cnd, &xs, &ys);
        }
        return r;
    }
    case N_COMMA: gen(c, n->a); return gen(c, n->b);
    }
    ERR(c, "internal: bad expression node %d", n->kind);
}

/* ---- statements ---- */
static void frame_in(cg *c) { if (++c->depth > c->maxdepth) c->maxdepth = c->depth; if (c->depth > 60) ERR(c, "control flow nested too deeply"); }
static void frame_out(cg *c) { c->depth--; }

static void gen_cond_break(cg *c, node *cond)
{
    val v = gen(c, cond);
    ir_inst *q = emit(c, IR_BRKIF);
    q->src[0] = (u16)v.reg; q->swz[0] = v.swz;
}

static void gen_stmt(cg *c, node *n)
{
    if (!n) return;
    int mark = c->nt, save_start = c->stmt_start;
    c->stmt_start = c->n;
    c->line = n->line;
    switch (n->kind) {
    case S_NOP: break;
    case S_BLOCK: gen_stmts(c, n->a); break;
    case S_DECL: {
        sym *y = n->sym;
        if (y->storage == ST_LOCAL) { y->reg = new_var(c, ty_regs(&y->ty)); y->gen_id = c->gen_id; }
        else sym_reg(c, y);
        if (n->a) assign_var(c, y->reg, y->ty, gen(c, n->a));
        break;
    }
    case S_EXPR: gen(c, n->a); break;
    case S_IF: {
        if (n->a->kind == N_CONST) { gen_stmt(c, n->a->cval[0] != 0 ? n->b : n->c); break; }
        val v = gen(c, n->a);
        int i_if = c->n;
        ir_inst *q = emit(c, IR_IF);
        q->src[0] = (u16)v.reg; q->swz[0] = v.swz;
        frame_in(c);
        gen_stmt(c, n->b);
        int i_else = -1;
        if (n->c) { i_else = c->n; emit(c, IR_ELSE); gen_stmt(c, n->c); }
        int i_end = c->n;
        emit(c, IR_ENDIF);
        frame_out(c);
        c->code[i_if].imm = i_else >= 0 ? i_else : i_end;
        c->code[i_if].imm2 = i_end;
        if (i_else >= 0) c->code[i_else].imm = i_end;
        break;
    }
    case S_FOR: case S_WHILE: case S_DO: {
        node *init = n->kind == S_FOR ? n->a : NULL, *cond = n->kind == S_FOR ? n->b : n->a;
        node *step = n->kind == S_FOR ? n->c : NULL, *body = n->kind == S_FOR ? n->d : n->b;
        if (init) gen_stmt(c, init);
        int i_loop = c->n;
        emit(c, IR_LOOP);
        frame_in(c);
        if (n->kind != S_DO && cond) { int m2 = c->nt; gen_cond_break(c, cond); c->nt = m2; }
        gen_stmt(c, body);
        int i_join = c->n;
        emit(c, IR_CONTJOIN);
        if (step) { int m2 = c->nt; gen(c, step); c->nt = m2; }
        if (n->kind == S_DO) { int m2 = c->nt; gen_cond_break(c, cond); c->nt = m2; }
        int i_end = c->n;
        ir_inst *e = emit(c, IR_ENDLOOP);
        e->imm = i_loop;
        frame_out(c);
        c->code[i_loop].imm = i_end; c->code[i_loop].imm2 = i_join;
        break;
    }
    case S_SWITCH: {
        val sel = gen(c, n->a);
        val keep = v_reg(new_var(c, 1), ty_make(B_FLOAT, 1, 1));
        op3(c, IR_MOV, keep, 1, &sel, NULL, NULL);
        val flag = v_reg(new_var(c, 1), ty_make(B_BOOL, 1, 1)), none = v_reg(new_var(c, 1), ty_make(B_BOOL, 1, 1));
        val zero = v_const1(c, 0), one = v_const1(c, 1);
        op3(c, IR_MOV, flag, 1, &zero, NULL, NULL);
        op3(c, IR_MOV, none, 1, &one, NULL, NULL);
        for (node *s = n->b; s; s = s->next)
            if (s->kind == S_CASE) { val q = e2(c, IR_SNE, B_BOOL, 1, keep, v_const1(c, s->a->cval[0])); op3(c, IR_AND, none, 1, &none, &q, NULL); c->nt = mark; }
        int i_loop = c->n;
        emit(c, IR_LOOP);
        frame_in(c);
        for (node *s = n->b; s; s = s->next) {
            if (s->kind == S_CASE) { val q = e2(c, IR_SEQ, B_BOOL, 1, keep, v_const1(c, s->a->cval[0])); op3(c, IR_OR, flag, 1, &flag, &q, NULL); c->nt = mark; }
            else if (s->kind == S_DEFAULT) op3(c, IR_OR, flag, 1, &flag, &none, NULL);
            else {
                int i_if = c->n;
                ir_inst *q = emit(c, IR_IF);
                q->src[0] = (u16)flag.reg; q->swz[0] = flag.swz;
                frame_in(c);
                gen_stmt(c, s);
                frame_out(c);
                c->code[i_if].imm = c->code[i_if].imm2 = c->n;
                emit(c, IR_ENDIF);
            }
        }
        emit(c, IR_BRK);
        int i_join = c->n;
        emit(c, IR_CONTJOIN);
        ir_inst *e = emit(c, IR_ENDLOOP);
        e->imm = i_loop;
        frame_out(c);
        c->code[i_loop].imm = c->n - 1; c->code[i_loop].imm2 = i_join;
        break;
    }
    case S_BREAK: emit(c, IR_BRK); break;
    case S_CONT: emit(c, IR_CONT); break;
    case S_DISCARD: emit(c, IR_KILL); c->uses_kill = 1; break;
    case S_RETURN: {
        if (n->a) {
            val v = gen(c, n->a);
            val ret = c->fst[c->nfst - 1].ret;
            assign_var(c, ret.reg, ret.ty, v);
        }
        if (c->fst[c->nfst - 1].frame) emit(c, IR_RET);
        break;
    }
    default: ERR(c, "internal: bad statement node %d", n->kind);
    }
    c->nt = mark;
    c->stmt_start = save_start;
}

/* ---- finishing a stage: lay out the register file ---- */
static void finish(cg *c, ir_prog *p, int nslots)
{
    /* which uniform slots are read directly */
    u8 *used = calloc(1, (size_t)nslots + 1);
    for (int i = 0; i < c->n; i++) {
        ir_inst *q = &c->code[i];
        if (q->op >= IR_IF && q->op != IR_IF && q->op != IR_BRKIF && q->op != IR_KILLIF) continue;
        for (int k = 0; k < 3; k++) if ((q->src[k] & SP_MASK) == SP_U && (q->src[k] & 0x3FFF) < nslots) used[q->src[k] & 0x3FFF] = 1;
        if ((q->op == IR_MATINV || q->op == IR_MATDET) && (q->src[0] & SP_MASK) == SP_U)
            for (int k = 0; k < q->imm; k++) if ((q->src[0] & 0x3FFF) + k < nslots) used[(q->src[0] & 0x3FFF) + k] = 1;
    }
    int *umap = malloc(sizeof(int) * (size_t)(nslots + 1));
    int nu = 0;
    for (int i = 0; i < nslots; i++) umap[i] = used[i] ? nu++ : -1;
    int ubase = c->nv, cbase = ubase + nu, tbase = cbase + c->nconsts;
    p->nregs = tbase + c->maxt + 1;
    if (p->nregs > 65000) { free(used); free(umap); ERR(c, "shader too large (%d registers)", p->nregs); }
    #define MAP(r) ((u16)(((r) & SP_MASK) == SP_V ? (r) : ((r) & SP_MASK) == SP_U ? ubase + PGL_MAX(umap[(r) & 0x3FFF], 0) : \
                          ((r) & SP_MASK) == SP_C ? cbase + ((r) & 0x3FFF) : tbase + ((r) & 0x3FFF)))
    for (int i = 0; i < c->n; i++) {
        ir_inst *q = &c->code[i];
        int op = q->op;
        int ctl = op >= IR_IF;
        if (!ctl || op == IR_IF || op == IR_BRKIF || op == IR_KILLIF) for (int k = 0; k < 3; k++) q->src[k] = MAP(q->src[k]);
        if (!ctl) q->dst = MAP(q->dst);
        if (op == IR_LDA || op == IR_STA) q->imm = MAP(q->imm);
    }
    p->ubc = malloc(sizeof(ir_ubc) * (size_t)(nu + 1));
    p->nubc = 0;
    for (int i = 0; i < nslots; i++) if (used[i]) { p->ubc[p->nubc].reg = (u16)(ubase + umap[i]); p->ubc[p->nubc].slot = (u16)i; p->nubc++; }
    for (int i = 0; i < c->nconsts; i++) c->consts[i].reg = (u16)(cbase + i);
    p->consts = c->consts; p->nconsts = c->nconsts;
    p->code = c->code; p->ncode = c->n;
    p->uses_kill = c->uses_kill; p->uses_ddx = c->uses_ddx; p->writes_depth = c->writes_depth; p->uses_tex = c->uses_tex;
    p->max_loop_depth = c->maxdepth;
    free(used); free(umap);
    #undef MAP
}

/* ==== the linker ========================================================= */
typedef struct { char *buf; size_t len, cap; } lbuf;
static void lerr(lbuf *b, const char *fmt, ...)
{
    char t[400];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    size_t n = strlen(t);
    if (b->len + n + 1 > b->cap) { b->cap = (b->len + n + 1) * 2; b->buf = realloc(b->buf, b->cap); }
    memcpy(b->buf + b->len, t, n + 1);
    b->len += n;
}

static void add_uniform_entries(glsl_program *p, const char *name, const type *t, int slot, int state, const float *init, int *cap)
{
    if (t->base == B_STRUCT) {
        int cnt = t->arr > 0 ? t->arr : 1, es = 0;
        for (int f = 0; f < t->st->nf; f++) es += ty_regs(&t->st->f[f].ty);
        for (int e = 0; e < cnt; e++) {
            int off = 0;
            for (int f = 0; f < t->st->nf; f++) {
                char nm[96];
                if (t->arr) pgl_snprintf(nm, sizeof nm, "%s[%d].%s", name, e, t->st->f[f].name);
                else pgl_snprintf(nm, sizeof nm, "%s.%s", name, t->st->f[f].name);
                add_uniform_entries(p, nm, &t->st->f[f].ty, slot + e * es + off, state, NULL, cap);
                off += ty_regs(&t->st->f[f].ty);
            }
        }
        return;
    }
    if (p->nuniforms == *cap) { *cap = *cap ? *cap * 2 : 32; p->uniforms = realloc(p->uniforms, sizeof(pgl_uniform) * (size_t)*cap); }
    pgl_uniform *u = &p->uniforms[p->nuniforms++];
    memset(u, 0, sizeof *u);
    if (t->arr) pgl_snprintf(u->name, sizeof u->name, "%s[0]", name); else pgl_snprintf(u->name, sizeof u->name, "%s", name);
    u->gltype = ty_gl(t); u->size = t->arr > 0 ? t->arr : 1; u->slot = slot; u->stride = t->cols; u->cols = t->cols; u->rows = t->rows;
    u->base = t->base == B_FLOAT ? 0 : t->base == B_INT ? 1 : t->base == B_BOOL ? 2 : t->base == B_SAMPLER ? 3 : 4;
    u->state = 0; u->active = !state; u->sampler_target = t->samp;
    if (init) for (int e = 0; e < u->size * t->cols; e++) memcpy(p->init[slot + e], init + e * t->rows, sizeof(float) * t->rows);
}

static const char *vary_vs_name(const char *fs_name, const char **back)
{
    *back = NULL;
    if (!strcmp(fs_name, "gl_Color")) { *back = "gl_BackColor"; return "gl_FrontColor"; }
    if (!strcmp(fs_name, "gl_SecondaryColor")) { *back = "gl_BackSecondaryColor"; return "gl_FrontSecondaryColor"; }
    return fs_name;
}

static sym *find_gsym(glsl_shader *s, const char *name)
{
    for (int i = 0; i < s->ngsyms; i++) if (!strcmp(s->gsyms[i]->name, name)) return s->gsyms[i];
    return NULL;
}

static void cg_init(cg *c, glsl_shader *s, glsl_program *p, int stage)
{
    memset(c, 0, sizeof *c);
    c->sh = s; c->prog = p; c->stage = stage; c->gen_id = ++g_gen_id;
}

static void gen_main(cg *c)
{
    func *m = NULL;
    for (int i = 0; i < c->sh->nfuncs; i++) if (!strcmp(c->sh->funcs[i]->name, "main")) m = c->sh->funcs[i];
    for (int i = 0; i < c->sh->nfuncs; i++) for (func *f = c->sh->funcs[i]; f; f = f->next) f->inlining = 0;
    for (node *d = c->sh->global_inits; d; d = d->next) gen_stmt(c, d);
    int frame = has_inner_return(m->body);
    memset(&c->fst[0], 0, sizeof c->fst[0]);
    c->fst[0].fn = m; c->fst[0].frame = frame; c->nfst = 1;
    int start = c->n;
    if (frame) emit(c, IR_FUNC);
    m->inlining = 1;
    gen_stmts(c, m->body->a);
    m->inlining = 0;
    if (frame) { ir_inst *e = emit(c, IR_ENDFUNC); e->imm = start; c->code[start].imm = c->n - 1; }
}

glsl_program *glsl_link(glsl_shader *vs, glsl_shader *fs, const glsl_binding *attr_bind, const glsl_binding *frag_bind, char **log)
{
    lbuf lb = { 0 };
    lerr(&lb, "");
    glsl_program *p = pgl_zalloc(sizeof *p);
    int ucap = 0;
    volatile int ok = 1;
    p->pos_reg = p->psize_reg = p->clipdist_reg = p->clipvertex_reg = p->depth_reg = -1;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) p->color_reg[i] = -1;
    cg cv, cf;
    memset(&cv, 0, sizeof cv); memset(&cf, 0, sizeof cf);

    /* ---- 1. uniforms: one storage for both stages ---- */
    glsl_shader *sh[2] = { vs, fs };
    struct { char *name; type ty; int slot; } *uni = NULL;
    int nuni = 0, nslots = 0;
    for (int st = 0; st < 2; st++)
        for (int i = 0; i < sh[st]->ngsyms; i++) {
            sym *y = sh[st]->gsyms[i];
            if (y->storage != ST_UNIFORM || (y->state && !y->used)) continue;
            int k;
            for (k = 0; k < nuni; k++) if (!strcmp(uni[k].name, y->name)) break;
            if (k < nuni) {
                if (!ty_equal(&uni[k].ty, &y->ty)) { lerr(&lb, "ERROR: uniform '%s' is declared with different types in the vertex and fragment shader\n", y->name); ok = 0; }
                y->slot = uni[k].slot;
                continue;
            }
            uni = realloc(uni, sizeof *uni * (size_t)(nuni + 1));
            uni[nuni].name = y->name; uni[nuni].ty = y->ty; uni[nuni].slot = nslots;
            y->slot = nslots;
            nslots += ty_regs(&y->ty);
            nuni++;
        }
    if (nslots > 0x3FF0) { lerr(&lb, "ERROR: too many uniforms\n"); ok = 0; nslots = 0; nuni = 0; }
    p->nslots = nslots;
    p->init = pgl_zalloc(sizeof(float[4]) * (size_t)(nslots + 1));
    for (int k = 0; k < nuni && ok; k++) {
        sym *y = NULL;
        for (int st = 0; st < 2 && !y; st++) { sym *q = find_gsym(sh[st], uni[k].name); if (q && q->storage == ST_UNIFORM) y = q; }
        if (y->state) {
            if (p->nuniforms == ucap) { ucap = ucap ? ucap * 2 : 32; p->uniforms = realloc(p->uniforms, sizeof(pgl_uniform) * (size_t)ucap); }
            pgl_uniform *u = &p->uniforms[p->nuniforms++];
            memset(u, 0, sizeof *u);
            pgl_snprintf(u->name, sizeof u->name, "%s", y->name);
            u->slot = uni[k].slot; u->state = y->state; u->size = ty_regs(&y->ty); u->stride = 1; u->cols = y->ty.cols; u->rows = y->ty.rows;
            p->state_mask[y->state >> 5] |= 1u << (y->state & 31);
        } else add_uniform_entries(p, y->name, &y->ty, uni[k].slot, 0, y->init ? y->init->cval : NULL, &ucap);
    }
    free(uni);

    if (ok && setjmp(vs->fail) == 0) {
        /* ---- 2. vertex inputs ---- */
        cg_init(&cv, vs, p, GLSL_VERTEX);
        u32 taken = 0;
        int acap = 0;
        for (int pass = 0; pass < 2; pass++)           /* explicit locations first */
            for (int i = 0; i < vs->ngsyms; i++) {
                sym *y = vs->gsyms[i];
                if (!(y->storage == ST_IN || y->storage == ST_BUILTIN_IN)) continue;
                int builtin = y->bi == BV_ATTR || y->storage == ST_BUILTIN_IN;
                if (builtin && !y->used) continue;
                int loc = -1, slots = y->ty.cols;
                if (builtin) {
                    static const struct { const char *n; int src; } bi[] = {
                        { "gl_Vertex", 0 }, { "gl_Normal", PGL_ATTR_NORMAL }, { "gl_Color", PGL_ATTR_COLOR }, { "gl_SecondaryColor", PGL_ATTR_COLOR2 },
                        { "gl_FogCoord", PGL_ATTR_FOG }, { "gl_MultiTexCoord0", PGL_ATTR_TEX0 }, { "gl_MultiTexCoord1", PGL_ATTR_TEX0 + 1 },
                        { "gl_MultiTexCoord2", PGL_ATTR_TEX0 + 2 }, { "gl_MultiTexCoord3", PGL_ATTR_TEX0 + 3 }, { "gl_MultiTexCoord4", PGL_ATTR_TEX0 + 4 },
                        { "gl_MultiTexCoord5", PGL_ATTR_TEX0 + 5 }, { "gl_MultiTexCoord6", PGL_ATTR_TEX0 + 6 }, { "gl_MultiTexCoord7", PGL_ATTR_TEX0 + 7 },
                        { "gl_VertexID", PGL_ATTR_VERTEXID }, { "gl_InstanceID", PGL_ATTR_INSTANCEID },
                    };
                    if (pass) continue;
                    for (size_t k = 0; k < PGL_COUNT(bi); k++) if (!strcmp(bi[k].n, y->name)) loc = bi[k].src;
                    if (loc == 0) taken |= 1;
                } else {
                    loc = y->location;
                    for (const glsl_binding *b = attr_bind; b && b->name && loc < 0; b++) if (!strcmp(b->name, y->name)) loc = b->loc;
                    if ((loc >= 0) != (pass == 0)) continue;
                    if (loc < 0) {
                        for (loc = 0; loc + slots <= PGL_MAX_ATTRIBS; loc++) if (!(taken & (((1u << slots) - 1) << loc))) break;
                    }
                    if (loc < 0 || loc + slots > PGL_MAX_ATTRIBS) { lerr(&lb, "ERROR: no free location for attribute '%s'\n", y->name); ok = 0; continue; }
                    taken |= ((1u << slots) - 1) << loc;
                    if (p->nattribs == acap) { acap = acap ? acap * 2 : 16; p->attribs = realloc(p->attribs, sizeof(pgl_attrib) * (size_t)acap); }
                    pgl_attrib *a = &p->attribs[p->nattribs++];
                    memset(a, 0, sizeof *a);
                    pgl_snprintf(a->name, sizeof a->name, "%s", y->name);
                    a->gltype = ty_gl(&y->ty); a->location = loc; a->slots = slots;
                }
                y->reg = new_var(&cv, slots); y->gen_id = cv.gen_id;
                for (int k = 0; k < slots && p->nvs_in < 48; k++) {
                    p->vs_in[p->nvs_in].reg = (u16)(y->reg + k); p->vs_in[p->nvs_in].src = (u8)(loc + k); p->vs_in[p->nvs_in].slot = (u8)k;
                    p->nvs_in++;
                }
            }
        p->vs.nin = cv.nv;

        /* ---- 3. varyings: fragment inputs matched to vertex outputs ---- */
        cg_init(&cf, fs, p, GLSL_FRAGMENT);
        for (int i = 0; i < fs->ngsyms; i++) {
            sym *y = fs->gsyms[i];
            if (!(y->storage == ST_IN || y->storage == ST_BUILTIN_IN) || !y->used) continue;
            int regs = ty_regs(&y->ty);
            y->reg = new_var(&cf, regs); y->gen_id = cf.gen_id;
            if (y->storage == ST_BUILTIN_IN) {
                int src = y->bi == BV_FRAGCOORD ? PGL_FIN_FRAGCOORD : y->bi == BV_FRONTFACING ? PGL_FIN_FACING : PGL_FIN_POINTCOORD;
                p->fs_in[p->nfs_in].reg = (u16)y->reg; p->fs_in[p->nfs_in].src = (s16)src; p->nfs_in++;
                continue;
            }
            const char *back, *vn = vary_vs_name(y->name, &back);
            sym *o = find_gsym(vs, vn), *ob = back ? find_gsym(vs, back) : NULL;
            if (o && o->storage != ST_OUT) o = NULL;
            if (!o && strncmp(y->name, "gl_", 3)) { lerr(&lb, "ERROR: fragment shader input '%s' is not an output of the vertex shader\n", y->name); ok = 0; continue; }
            if (o && (o->ty.rows != y->ty.rows || o->ty.cols != y->ty.cols || o->ty.arr != y->ty.arr || o->ty.base != y->ty.base)) {
                lerr(&lb, "ERROR: '%s' has different types in the vertex and fragment shader\n", y->name); ok = 0; continue;
            }
            if (p->nvary + regs > PGL_MAX_VARYING) { lerr(&lb, "ERROR: too many varyings\n"); ok = 0; continue; }
            int oreg = -1, breg = -1;
            if (o && (o->used || strncmp(vn, "gl_", 3))) { oreg = new_var(&cv, regs); o->reg = oreg; o->gen_id = cv.gen_id; }
            if (ob && ob->used) { breg = new_var(&cv, regs); ob->reg = breg; ob->gen_id = cv.gen_id; }
            for (int k = 0; k < regs; k++) {
                int slot = p->nvary++;
                p->vary[slot].reg = (s16)(oreg >= 0 ? oreg + k : -1);
                p->vary[slot].back = (s16)(breg >= 0 ? breg + k : -1);
                p->vary[slot].flags = (u8)((y->qual | (o ? o->qual : 0)) & (Q_FLAT | Q_NOPERSP));
                if (back) p->vary[slot].flags |= PGL_VARY_COLOR;
                p->vary[slot].ncomp = y->ty.rows;
                if (k == 0) pgl_snprintf(p->vary_name[slot], sizeof p->vary_name[slot], "%s", y->name);
                p->fs_in[p->nfs_in].reg = (u16)(y->reg + k); p->fs_in[p->nfs_in].src = (s16)slot; p->nfs_in++;
            }
        }
        p->fs.nin = cf.nv;

        /* ---- 4. the vertex program ---- */
        if (ok) {
            gen_main(&cv);
            for (int i = 0; i < vs->ngsyms; i++) {
                sym *y = vs->gsyms[i];
                if (y->gen_id != cv.gen_id || y->reg < 0) continue;
                if (y->bi == BV_POSITION) p->pos_reg = y->reg;
                else if (y->bi == BV_POINTSIZE) p->psize_reg = y->reg;
                else if (y->bi == BV_CLIPVERTEX) p->clipvertex_reg = y->reg;
                else if (y->bi == BV_CLIPDIST) { p->clipdist_reg = y->reg; p->nclipdist = 8; }
            }
            finish(&cv, &p->vs, nslots);
            cv.code = NULL; cv.consts = NULL;
        }
    } else ok = 0;
    if (vs->errors) { lerr(&lb, "%s", vs->log ? vs->log : ""); vs->errors = 0; }

    if (ok && setjmp(fs->fail) == 0) {
        /* ---- 5. the fragment program and its outputs ---- */
        gen_main(&cf);
        int next_loc = 0;
        for (int i = 0; i < fs->ngsyms; i++) {
            sym *y = fs->gsyms[i];
            if (y->bi == BV_FRAGCOLOR && y->gen_id == cf.gen_id && y->reg >= 0) { p->color_reg[0] = y->reg; p->frag_broadcast = 1; }
            else if (y->bi == BV_FRAGDATA && y->gen_id == cf.gen_id && y->reg >= 0) for (int k = 0; k < PGL_MAX_DRAWBUFS; k++) p->color_reg[k] = y->reg + k;
            else if (y->bi == BV_FRAGDEPTH && y->gen_id == cf.gen_id && y->reg >= 0) p->depth_reg = y->reg;
            else if (y->storage == ST_OUT && !y->bi) {
                int loc = y->location;
                for (const glsl_binding *b = frag_bind; b && b->name && loc < 0; b++) if (!strcmp(b->name, y->name)) loc = b->loc;
                if (loc < 0) loc = next_loc;
                int cnt = y->ty.arr > 0 ? y->ty.arr : 1;
                next_loc = loc + cnt;
                if (loc + cnt > PGL_MAX_DRAWBUFS) { lerr(&lb, "ERROR: fragment output '%s': location out of range\n", y->name); ok = 0; continue; }
                if (y->gen_id != cf.gen_id || y->reg < 0) continue;
                for (int k = 0; k < cnt; k++) p->color_reg[loc + k] = y->reg + k;
                if (!p->frag_out_names[loc]) { p->frag_out_names[loc] = malloc(strlen(y->name) + 1); strcpy(p->frag_out_names[loc], y->name); }
            }
        }
        finish(&cf, &p->fs, nslots);
        cf.code = NULL; cf.consts = NULL;
    } else ok = 0;
    if (fs->errors) { lerr(&lb, "%s", fs->log ? fs->log : ""); fs->errors = 0; }
    free(cv.code); free(cv.consts); free(cf.code); free(cf.consts);

    if (log) *log = lb.buf; else free(lb.buf);
    if (!ok) { glsl_program_free(p); return NULL; }
    return p;
}

void ir_free(ir_prog *p) { free(p->code); free(p->ubc); free(p->consts); memset(p, 0, sizeof *p); }

void glsl_program_free(glsl_program *p)
{
    if (!p) return;
    ir_free(&p->vs); ir_free(&p->fs);
    free(p->uniforms); free(p->init); free(p->attribs);
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) free(p->frag_out_names[i]);
    free(p);
}

int glsl_find_uniform(const glsl_program *p, const char *name, int *elem)
{
    char base[96];
    size_t n = strlen(name);
    int idx = 0, has_idx = 0;
    if (n >= sizeof base) return -1;
    strcpy(base, name);
    if (n > 2 && base[n - 1] == ']') {
        char *b = strrchr(base, '[');
        if (b) { idx = atoi(b + 1); *b = 0; has_idx = 1; }
    }
    for (int i = 0; i < p->nuniforms; i++) {
        const pgl_uniform *u = &p->uniforms[i];
        if (u->state) continue;
        if (!strcmp(u->name, name)) { if (elem) *elem = 0; return i; }
        size_t ul = strlen(u->name);
        if (ul > 3 && !strcmp(u->name + ul - 3, "[0]") && strlen(base) == ul - 3 && !strncmp(u->name, base, ul - 3)) {
            if (idx < 0 || idx >= u->size) return -1;
            if (elem) *elem = has_idx ? idx : 0;
            return i;
        }
    }
    return -1;
}

/* ==== compile ============================================================ */
glsl_shader *glsl_compile(int stage, const char *src, char **log)
{
    glsl_shader *volatile s = pgl_zalloc(sizeof *s);
    s->stage = stage;
    volatile int ok = 0;
    if (setjmp(s->fail) == 0) {
        pp_run(s, src);
        parse_unit(s);
        ok = 1;
    }
    if (log) {
        *log = malloc(s->loglen + 1);
        memcpy(*log, s->log ? s->log : "", s->loglen);
        (*log)[s->loglen] = 0;
    }
    free(s->log); s->log = NULL; s->loglen = s->logcap = 0;
    s->errors = 0;
    if (!ok) { glsl_shader_free(s); return NULL; }
    return s;
}

void glsl_shader_free(glsl_shader *s)
{
    if (!s) return;
    free(s->log);
    ar_free(&s->ar);
    free(s);
}
int glsl_shader_version(const glsl_shader *s) { return s->version; }

/* ==== IR dump ============================================================ */
static const char *const opnames[IR_COUNT] = {
    "NOP", "MOV", "ADD", "MUL", "DIV", "MAD", "MIN", "MAX", "FLOOR", "CEIL", "FRACT", "TRUNC", "ROUND", "ROUNDEVEN", "SIGN", "MOD", "RCP", "RSQ",
    "SQRT", "EXP2", "LOG2", "POW", "EXP", "LOG", "SIN", "COS", "TAN", "ASIN", "ACOS", "ATAN", "ATAN2", "LRP", "CLAMP", "STEP", "SSTEP", "IDIV", "IMOD",
    "BAND", "BOR", "BXOR", "BNOT", "SHL", "SHR", "SLT", "SLE", "SGT", "SGE", "SEQ", "SNE", "AND", "OR", "XOR", "NOT", "SEL", "ISNAN", "ISINF",
    "DP2", "DP3", "DP4", "ANY2", "ANY3", "ANY4", "ALL2", "ALL3", "ALL4", "EQ2", "EQ3", "EQ4", "MATINV", "MATDET", "DDX", "DDY", "LDA", "STA", "LDU",
    "TEX", "TXB", "TXL", "TXD", "TXF", "TXS",
    "IADD", "ISUB", "IMUL", "INEG", "IMIN", "IMAX", "UMIN", "UMAX", "IAND", "IOR", "IXOR", "INOT", "ISHL", "ISHR", "USHR", "ILT", "IGE", "IEQ", "INE", "ULT", "UGE",
    "FLT", "FGE", "FEQ", "FNE", "ITOF", "UTOF", "FTOI", "FTOU", "MOVC", "IF", "ELSE", "ENDIF", "LOOP", "ENDLOOP", "BRK", "BRKIF", "CONT", "CONTJOIN", "FUNC", "ENDFUNC", "RET",
    "KILL", "KILLIF",
};
const char *ir_op_name(int op) { return op >= 0 && op < IR_COUNT && opnames[op] ? opnames[op] : "?"; }

void ir_dump(const ir_prog *p, void (*out)(const char *line, void *ctx), void *ctx)
{
    char b[256];
    pgl_snprintf(b, sizeof b, "; %d instructions, %d registers (%d inputs, %d uniform slots, %d constants)", p->ncode, p->nregs, p->nin, p->nubc, p->nconsts);
    out(b, ctx);
    for (int i = 0; i < p->ncode; i++) {
        const ir_inst *q = &p->code[i];
        char m[5], s[3][24];
        int k = 0;
        for (int c = 0; c < 4; c++) if (q->wmask & (1 << c)) m[k++] = "xyzw"[c];
        m[k] = 0;
        for (int j = 0; j < 3; j++)
            pgl_snprintf(s[j], sizeof s[j], "%sr%d.%c%c%c%c", (q->mod & MOD_NEG(j)) ? "-" : "", q->src[j], "xyzw"[SWZ(q->swz[j], 0)], "xyzw"[SWZ(q->swz[j], 1)],
                         "xyzw"[SWZ(q->swz[j], 2)], "xyzw"[SWZ(q->swz[j], 3)]);
        pgl_snprintf(b, sizeof b, "%4d  %-8s r%d.%s <- %s %s %s  imm %d %d %d", i, ir_op_name(q->op), q->dst, m, s[0], s[1], s[2], q->imm, q->imm2, q->imm3);
        out(b, ctx);
    }
}
