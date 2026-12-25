/*
 * gen9_comp.c - the shader compiler of the Intel Gen9 backend: shader IR
 * (ir.h) -> EU machine code, SIMD8 vertex and SIMD8 / SIMD16 fragment
 * kernels.
 *
 * Three steps:
 *  1. Translation. Every component of an IR register becomes a virtual
 *     register with one 32-bit channel per lane (1 GRF in SIMD8, 2 in
 *     SIMD16); IR instructions become machine instructions on them (`mi`).
 *     Uniforms and constants are scalars in the push constants (or
 *     immediates); messages (sampler, render target, URB) get contiguous
 *     payload registers.
 *  2. Register allocation: linear scan over live intervals (lane-aware
 *     around loops, see intervals()). When it fails the cheapest long
 *     interval is spilled to scratch memory and the scan repeats (SIMD8;
 *     a SIMD16 kernel that does not fit is simply not used).
 *  3. Encoding to 128-bit native instructions, with jump distances.
 *
 * Control flow uses the hardware's per-lane IF / ELSE / ENDIF / BREAK /
 * WHILE. The hardware has no "leave two loops", so inlined function bodies
 * with RET and loop bodies with CONT are one-trip loops, and an exit through
 * several of them carries its target depth in a register (scope_exit()).
 * Discarded lanes are cleared from f0.1, which masks the render target
 * write; they go on executing (helper lanes for derivatives) except that they
 * leave loops.
 */
#include "gen9_eu.h"
#include "glenums.h"

enum { K_NONE, K_V, K_G, K_IMM, K_NULL, K_FLAG };
typedef struct mo { u8 k, type, neg, abs, off, sub, vs, w, hs; s16 v; u32 imm; } mo;   /* operand: K_V v + off GRFs + sub bytes; K_G: v = GRF */
typedef struct mi {
    u8 op, exec, cond, pred, flag, sat, nomask, qtr, fn, mlen, rlen, eot, fake;   /* pred: 1 f, 2 !f; flag: f0.flag */
    int match;                   /* WHILE: its DO */
    u32 desc;
    mo d, s[3];
} mi;
typedef struct vreg { u8 size, nospill, high; s16 fix; int first, last; u8 first_read; int refs, slot; s16 phys; } vreg;
enum { SC_LOOP, SC_CONT, SC_FUNC };
typedef struct { u8 kind, pass, landed, killpass; int start, end; } scope;

typedef struct comp {
    const glsl_program *gp; const ir_prog *p; gen9_shader *s; const gen9_fs_key *key;
    int fs, w, P;                /* lanes, GRFs per value */
    mi *m; int nm, cm;
    vreg *v; int nv, cv;
    int *map;                    /* IR register * 4 + component -> vreg, -1 */
    s16 *kind;                   /* IR register -> -1 ordinary, uniform slot, or 0x4000 | constant index */
    u8 *used;                    /* components of IR registers that are read */
    s16 pushv[GEN9_MAX_PUSH / 8]; int push_max;
    mo dst[4]; int dtemp;
    scope sc[64]; int nsc;
    int xreg, live, has_kill, limit, nfixed, scratch, nospillfail;
    int bary, lbary, depthv, wv, attr[PGL_MAX_VARYING + 8];
    int bad; char *why;
} comp;

static void refuse(comp *c, const char *why) { if (!c->bad) { c->bad = 1; pgl_snprintf(c->why, 96, "%s", why); } }

/* ==== operands and instructions ========================================== */
static int newv(comp *c, int size)
{
    if (c->nv == c->cv) { c->cv = c->cv ? c->cv * 2 : 256; c->v = realloc(c->v, sizeof *c->v * (size_t)c->cv); }
    memset(&c->v[c->nv], 0, sizeof *c->v);
    c->v[c->nv].size = (u8)size; c->v[c->nv].fix = -1; c->v[c->nv].slot = -1;
    return c->nv++;
}
static mo V(int v, int type) { mo o = { .k = K_V, .type = (u8)type, .v = (s16)v, .vs = 4, .w = 3, .hs = 1 }; return o; }
static mo G(int nr, int type) { mo o = { .k = K_G, .type = (u8)type, .v = (s16)nr, .vs = 4, .w = 3, .hs = 1 }; return o; }
static mo off(mo o, int grfs) { o.off = (u8)(o.off + grfs); return o; }
static mo scalar(mo o, int sub) { o.sub = (u8)sub; o.vs = o.w = o.hs = 0; return o; }
static mo region(mo o, int sub, int vs, int w, int hs) { o.sub = (u8)sub; o.vs = (u8)vs; o.w = (u8)w; o.hs = (u8)hs; return o; }   /* encoded: vs/hs 0,1,2,4.. -> 0,1,2,3..; w 1,2,4,8 -> 0..3 */
static mo IU(u32 u) { mo o = { .k = K_IMM, .type = EU_UD, .imm = u }; return o; }
static mo ID(s32 i) { mo o = { .k = K_IMM, .type = EU_D, .imm = (u32)i }; return o; }
static mo IF(float f) { mo o = { .k = K_IMM, .type = EU_F, .imm = f2u(f) }; return o; }
static mo NUL(int type) { mo o = { .k = K_NULL, .type = (u8)type, .vs = 4, .w = 3, .hs = 1 }; return o; }
static mo FLAG(int sub) { mo o = { .k = K_FLAG, .type = EU_UW, .sub = (u8)(sub * 2) }; return o; }
static mo ty(mo o, int type) { o.type = (u8)type; return o; }
static mo neg(mo o) { if (o.k == K_IMM) { if (o.type == EU_F) o.imm ^= 0x80000000u; else o.imm = 0u - o.imm; } else o.neg ^= 1; return o; }
static mo T(comp *c, int type) { return V(newv(c, c->P), type); }

static mi *emit(comp *c, int op, mo d, mo a, mo b)
{
    if (c->nm == c->cm) { c->cm = c->cm ? c->cm * 2 : 512; c->m = realloc(c->m, sizeof *c->m * (size_t)c->cm); }
    mi *i = &c->m[c->nm++];
    memset(i, 0, sizeof *i);
    i->op = (u8)op; i->exec = (u8)c->w; i->d = d; i->s[0] = a; i->s[1] = b;
    return i;
}
static const mo NONE;

/* a 32-bit value the program reads as a scalar: in the push constants */
static mo load_uniform_const(comp *c, int slot, int comp_);
static mo push(comp *c, int kind, u32 v, int comp_)
{
    gen9_shader *s = c->s;
    int i;
    for (i = 0; i < s->npush; i++) if (s->push[i].kind == kind && s->push[i].v == v && s->push[i].comp == comp_) break;
    if (i == s->npush) {
        if (s->npush >= c->push_max) {               /* the push constants are full */
            if (kind == GEN9_PUSH_CONST) { mo t = T(c, EU_UD); emit(c, EU_MOV, t, IU(v), NONE); return ty(t, EU_F); }
            if (kind == GEN9_PUSH_UNIFORM) return load_uniform_const(c, (int)v, comp_);
            refuse(c, "too many uniforms"); i = 0;
        } else { s->push[i].kind = (u16)kind; s->push[i].v = v; s->push[i].comp = (u16)comp_; s->npush++; }
    }
    if (c->pushv[i / 8] < 0) { int n = newv(c, 1); c->v[n].fix = 0; c->pushv[i / 8] = (s16)n; }
    return scalar(V(c->pushv[i / 8], EU_F), (i % 8) * 4);
}
static mo no_imm(comp *c, mo o) { return o.k == K_IMM ? ty(push(c, GEN9_PUSH_CONST, o.imm, 0), o.type) : o; }

static mi *un(comp *c, int op, mo d, mo a) { return emit(c, op, d, op == EU_MOV ? a : no_imm(c, a), NONE); }
static mi *bin(comp *c, int op, mo d, mo a, mo b)      /* only src1 can be an immediate */
{
    if (a.k == K_IMM) {
        int comm = op == EU_ADD || op == EU_MUL || op == EU_AND || op == EU_OR || op == EU_XOR;
        if (comm && b.k != K_IMM) { mo t = a; a = b; b = t; } else a = no_imm(c, a);
    }
    return emit(c, op, d, a, b);
}
static mi *mad(comp *c, mo d, mo add, mo x, mo y) { add = no_imm(c, add); x = no_imm(c, x); y = no_imm(c, y); mi *i = emit(c, EU_MAD, d, add, x); i->s[2] = y; return i; }   /* add + x * y */
static mi *math(comp *c, int fn, mo d, mo a, mo b)
{
    a = no_imm(c, a);
    if (b.k != K_NONE) b = no_imm(c, b);
    mi *i = emit(c, EU_MATH, d, a, b); i->fn = (u8)fn; return i;
}
static mi *cmp(comp *c, int cond, mo d, mo a, mo b, int flag) { mi *i = bin(c, EU_CMP, d, a, b); i->cond = (u8)cond; i->flag = (u8)flag; return i; }
static mi *sel(comp *c, mo d, mo a, mo b, int pred) { a = no_imm(c, a); mi *i = emit(c, EU_SEL, d, a, b); i->pred = (u8)pred; return i; }          /* f0.0 ? a : b */
static mi *minmax(comp *c, int max, mo d, mo a, mo b)
{
    if (a.k == K_IMM && b.k != K_IMM) { mo t = a; a = b; b = t; }
    a = no_imm(c, a);
    mi *i = emit(c, EU_SEL, d, a, b); i->cond = max ? EU_CMOD_GE : EU_CMOD_L; return i;
}
static mi *scalar_mov(comp *c, mo d, mo a) { mi *i = emit(c, EU_MOV, d, a, NONE); i->exec = 1; i->nomask = 1; return i; }
/* arithmetic on fresh temporaries */
static mo tadd(comp *c, mo a, mo b) { mo t = T(c, EU_F); bin(c, EU_ADD, t, a, b); return t; }
static mo tmul(comp *c, mo a, mo b) { mo t = T(c, EU_F); bin(c, EU_MUL, t, a, b); return t; }
static mo tmad(comp *c, mo add, mo x, mo y) { mo t = T(c, EU_F); mad(c, t, add, x, y); return t; }
static mo tun(comp *c, int op, mo a) { mo t = T(c, EU_F); un(c, op, t, a); return t; }
static mo tmath(comp *c, int fn, mo a, mo b) { mo t = T(c, EU_F); math(c, fn, t, a, b); return t; }
static mo tcmp(comp *c, int cond, mo a, mo b) { mo t = T(c, a.type); cmp(c, cond, t, a, b, 0); return ty(t, EU_UD); }   /* all ones / 0 */
static mo tsel(comp *c, int cond, mo x, mo y, mo a, mo b) { mo t = T(c, a.type); cmp(c, cond, NUL(x.type), x, y, 0); sel(c, t, a, b, 1); return t; }   /* x cond y ? a : b */
static mo tabs(mo a) { if (a.k == K_IMM) a.imm &= 0x7FFFFFFFu; else { a.abs = 1; a.neg = 0; } return a; }

/* ==== IR registers ======================================================= */
static mo rd(comp *c, int reg, int comp_, int type)
{
    int k = c->kind[reg];
    if (k >= 0x4000) { mo o = IF(c->p->consts[k & 0x3FFF].v[comp_]); return ty(o, type); }
    if (k >= 0) return ty(push(c, GEN9_PUSH_UNIFORM, (u32)k, comp_), type);
    int *m = &c->map[reg * 4 + comp_];
    if (*m < 0) *m = newv(c, c->P);
    return V(*m, type);
}
static mo src(comp *c, const ir_inst *q, int k, int comp_, int type)
{
    mo o = rd(c, q->src[k], SWZ(q->swz[k], comp_), type);
    if (q->mod & MOD_ABS(k)) o = tabs(o);
    if (q->mod & MOD_NEG(k)) o = neg(o);
    return o;
}
static mo wreg(comp *c, int reg, int comp_, int type)
{
    int *m = &c->map[reg * 4 + comp_];
    if (c->kind[reg] != -1) refuse(c, "a program writes a uniform register");
    if (*m < 0) *m = newv(c, c->P);
    return V(*m, type);
}

/* ==== messages =========================================================== */
static u32 sampler_desc(comp *c, int bti, int samp, int msg, int mlen, int rlen)
{ return (u32)bti | (u32)samp << 8 | (u32)msg << 12 | (c->w == 16 ? 2u : 1u) << 17 | (u32)rlen << 20 | (u32)mlen << 25; }
static mi *send(comp *c, int op, int sfid, mo d, mo payload, u32 desc)
{
    mi *i = emit(c, op, d, payload, NONE);
    i->fn = (u8)sfid; i->desc = desc; i->mlen = (u8)((desc >> 25) & 15); i->rlen = (u8)((desc >> 20) & 31);
    return i;
}
static mo sample(comp *c, int bti, int samp, int msg, const mo *par, int n)
{
    int mlen = n * c->P, rlen = 4 * c->P;
    if (mlen > 11) { refuse(c, "a sampler message longer than 11 registers"); return T(c, EU_F); }
    mo pl = V(newv(c, mlen), EU_F), r = V(newv(c, rlen), EU_F);
    c->v[pl.v].nospill = c->v[r.v].nospill = 1;
    for (int i = 0; i < n; i++) {
        mo a = par[i];
        emit(c, EU_MOV, ty(off(pl, i * c->P), a.type), a, NONE);
    }
    send(c, EU_SEND, SFID_SAMPLER, ty(r, EU_UW), ty(pl, EU_UD), sampler_desc(c, bti, samp, msg, mlen, rlen));
    return r;
}
enum { MSG_SAMPLE, MSG_SAMPLE_B, MSG_SAMPLE_L, MSG_SAMPLE_C, MSG_SAMPLE_D, MSG_SAMPLE_B_C, MSG_SAMPLE_L_C, MSG_LD, MSG_RESINFO = 10, MSG_SAMPLE_D_C = 20 };

/* a vec4 of the uniform buffer by index (one per lane): the sampler's LD on a buffer surface of R32G32B32A32_FLOAT */
static mo load_uniform(comp *c, mo index)
{
    c->s->uses_ubo = 1;
    return sample(c, c->s->ubo_bti, 0, MSG_LD, &index, 1);
}
static mo load_uniform_const(comp *c, int slot, int comp_) { mo r = load_uniform(c, ID(slot)); return off(ty(r, EU_F), comp_ * c->P); }

static int tex_index(comp *c, int slot, int target)
{
    gen9_shader *s = c->s;
    for (int i = 0; i < s->ntex; i++) if (s->tex[i].slot == slot && s->tex[i].target == (target & (15 | PGL_TEX_SHADOW))) return i;
    if (s->ntex == GEN9_MAX_TEX) { refuse(c, "more than 16 textures"); return 0; }
    s->tex[s->ntex].slot = slot; s->tex[s->ntex].target = (u8)(target & (15 | PGL_TEX_SHADOW));
    return s->ntex++;
}

static void out_mov(comp *c, const ir_inst *q, int comp_, mo v)
{
    if (!(q->mod & MOD_SAT) && !v.neg && !v.abs) v.type = EU_UD;       /* 32 bits as they are: a float move would flush small integers */
    mi *i = emit(c, EU_MOV, wreg(c, q->dst, comp_, v.type), v, NONE);
    if (q->mod & MOD_SAT) i->sat = 1;
}

static mo to_int(comp *c, mo f) { mo t = T(c, EU_D); un(c, EU_MOV, t, f); return t; }

static void tex_inst(comp *c, const ir_inst *q)
{
    int tgt = q->imm2 & 15, shadow = (q->imm2 & PGL_TEX_SHADOW) != 0, icoord = (q->imm2 & PGL_TEX_INTCOORD) != 0, op = q->op;
    if (q->imm2 & (PGL_TEX_PROJ | PGL_TEX_OFFSET)) { refuse(c, "a projective or offset texture fetch"); return; }
    if (tgt == PGL_TEX_3D || tgt == PGL_TEX_2D_ARRAY) { refuse(c, "a 3D or array texture"); return; }
    int ti = tex_index(c, q->imm, q->imm2), bti = c->s->tex_base + ti;
    mo par[11]; int n = 0;
    if (op == IR_TXS) {
        mo l = icoord ? src(c, q, 0, 0, EU_D) : to_int(c, src(c, q, 0, 0, EU_F));
        mo r = ty(sample(c, bti, ti, MSG_RESINFO, &l, 1), EU_UD);
        for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) {
            if (icoord) out_mov(c, q, k, k == 2 ? IU(1) : off(r, k * c->P));
            else if (k < 2) { mo t = T(c, EU_F); emit(c, EU_MOV, t, off(r, k * c->P), NONE); out_mov(c, q, k, t); }
            else out_mov(c, q, k, IF(1.0f));
        }
        return;
    }
    if (op == IR_TXF) {
        par[0] = icoord ? src(c, q, 0, 0, EU_D) : to_int(c, src(c, q, 0, 0, EU_F));
        par[1] = tgt == PGL_TEX_1D ? ID(0) : icoord ? src(c, q, 0, 1, EU_D) : to_int(c, src(c, q, 0, 1, EU_F));
        par[2] = icoord ? src(c, q, 1, 0, EU_D) : to_int(c, src(c, q, 1, 0, EU_F));
        mo r = sample(c, bti, ti, MSG_LD, par, 3);
        for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) out_mov(c, q, k, off(r, k * c->P));
        return;
    }
    mo u = src(c, q, 0, 0, EU_F), v = tgt == PGL_TEX_1D ? IF(0.5f) : src(c, q, 0, 1, EU_F), w = NONE;
    if (tgt == PGL_TEX_CUBE) {                       /* the sampler wants the major axis at +-1 */
        w = src(c, q, 0, 2, EU_F);
        mo m1 = T(c, EU_F), m2 = T(c, EU_F);
        minmax(c, 1, m1, tabs(u), tabs(v)); minmax(c, 1, m2, m1, tabs(w));
        mo r = tmath(c, EU_MATH_INV, m2, NONE);
        u = tmul(c, u, r); v = tmul(c, v, r); w = tmul(c, w, r);
    }
    int msg = shadow ? MSG_SAMPLE_C : MSG_SAMPLE;
    if (shadow) { mo ref = T(c, EU_F); emit(c, EU_MOV, ref, src(c, q, 0, tgt == PGL_TEX_CUBE ? 3 : 2, EU_F), NONE)->sat = 1; par[n++] = ref; }
    if (!c->fs && op != IR_TXL && op != IR_TXD) { par[n++] = IF(0.0f); msg = shadow ? MSG_SAMPLE_L_C : MSG_SAMPLE_L; }   /* no derivatives: level 0 */
    else if (op == IR_TXB) { par[n++] = src(c, q, 1, 0, EU_F); msg = shadow ? MSG_SAMPLE_B_C : MSG_SAMPLE_B; }
    else if (op == IR_TXL) { par[n++] = src(c, q, 1, 0, EU_F); msg = shadow ? MSG_SAMPLE_L_C : MSG_SAMPLE_L; }
    if (op == IR_TXD) {
        if (tgt == PGL_TEX_CUBE) { refuse(c, "a cube map fetch with explicit derivatives"); return; }
        par[n++] = u; par[n++] = src(c, q, 1, 0, EU_F); par[n++] = src(c, q, 2, 0, EU_F);
        par[n++] = v;
        if (tgt == PGL_TEX_1D) { par[n++] = IF(0.0f); par[n++] = IF(0.0f); } else { par[n++] = src(c, q, 1, 1, EU_F); par[n++] = src(c, q, 2, 1, EU_F); }
        msg = shadow ? MSG_SAMPLE_D_C : MSG_SAMPLE_D;
    } else { par[n++] = u; par[n++] = v; if (w.k) par[n++] = w; }
    mo r = sample(c, bti, ti, msg, par, n);
    for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) {
        if (shadow) out_mov(c, q, k, k == 3 ? IF(1.0f) : r); else out_mov(c, q, k, off(r, k * c->P));
    }
}

/* ==== control flow ======================================================= */
static void open_scope(comp *c, int kind)
{
    if (c->nsc == 64) { refuse(c, "control flow nested too deeply"); return; }
    scope *s = &c->sc[c->nsc++];
    memset(s, 0, sizeof *s); s->kind = (u8)kind; s->start = c->nm;
    emit(c, EU_DO, NONE, NONE, NONE);
}
static void brk(comp *c, int pred, int flag) { mi *i = emit(c, EU_BREAK, NONE, NONE, NONE); i->pred = (u8)pred; i->flag = (u8)flag; }
/* the active lanes (those with f0.0, if pred) leave the scopes down to and including depth t (index in sc[]) */
static void scope_exit(comp *c, int t, int pred)
{
    int d = c->nsc - 1;
    if (t < d) {
        if (c->xreg < 0) c->xreg = newv(c, c->P);
        mi *i = emit(c, EU_MOV, V(c->xreg, EU_D), ID(t), NONE); i->pred = (u8)pred;
        for (int k = t + 1; k <= d; k++) c->sc[k].pass = 1;
        c->sc[t].landed = 1;
    }
    brk(c, pred, 0);
}
static void close_scope(comp *c, int once)
{
    if (!c->nsc) return;
    int k = c->nsc - 1;
    scope s = c->sc[k];
    if (once) scalar_mov(c, FLAG(0), ty(IU(0), EU_UW));
    mi *i = emit(c, EU_WHILE, NONE, NONE, NONE);
    i->match = s.start; i->pred = once ? 1 : 0; i->fake = (u8)once;
    c->m[s.start].fake = (u8)once;
    c->nsc--;
    if (s.pass) { cmp(c, EU_CMOD_L, NUL(EU_D), V(c->xreg, EU_D), ID(k), 0); brk(c, 1, 0); }     /* those that go further out */
    if (s.killpass && k > 0) brk(c, 2, 1);
    if (s.landed) emit(c, EU_MOV, V(c->xreg, EU_D), ID(0x7FFF), NONE);
}
static int find_scope(comp *c, int kind) { for (int k = c->nsc - 1; k >= 0; k--) if (c->sc[k].kind == kind) return k; return -1; }
/* does the block from `pc` (a LOOP or FUNC) contain CONT / RET of its own? */
static int block_has(const ir_prog *p, int pc, int what)
{
    int open = p->code[pc].op, close = open == IR_LOOP ? IR_ENDLOOP : IR_ENDFUNC, depth = 0;
    for (int i = pc; i < p->ncode; i++) {
        if (p->code[i].op == open) depth++;
        else if (p->code[i].op == close) { if (!--depth) return 0; }
        else if (p->code[i].op == what && depth == 1) return 1;
    }
    return 0;
}
static void kill_leave(comp *c)                       /* f0.1 is updated: dead lanes must not keep a loop running */
{
    if (!c->nsc) return;
    for (int k = 0; k < c->nsc; k++) c->sc[k].killpass = 1;
    brk(c, 2, 1);
}

/* ==== instructions ======================================================= */
static mo atan_(comp *c, mo x)
{
    mo ax = tabs(x);
    mo t1 = tmath(c, EU_MATH_INV, neg(ax), NONE);
    mo t2 = tmath(c, EU_MATH_FDIV, tadd(c, ax, IF(-1.0f)), tadd(c, ax, IF(1.0f)));
    mo t = tsel(c, EU_CMOD_G, ax, IF(0.4142135623730950f), t2, ax);
    t = tsel(c, EU_CMOD_G, ax, IF(2.414213562373095f), t1, t);
    mo y0 = tsel(c, EU_CMOD_G, ax, IF(0.4142135623730950f), IF(0.7853981633974483f), IF(0.0f));
    y0 = tsel(c, EU_CMOD_G, ax, IF(2.414213562373095f), IF(1.5707963267948966f), y0);
    mo z = tmul(c, t, t);
    mo y = tmad(c, IF(-1.38776856032e-1f), z, IF(8.05374449538e-2f));
    y = tmad(c, IF(1.99777106478e-1f), y, z); y = tmad(c, IF(-3.33329491539e-1f), y, z);
    y = tmul(c, tmul(c, y, z), t);
    y = tadd(c, tadd(c, y, t), y0);
    return tsel(c, EU_CMOD_L, x, IF(0.0f), neg(y), y);
}
static mo atan2_(comp *c, mo y, mo x)
{
    mo a = atan_(c, tmath(c, EU_MATH_FDIV, y, x));
    mo ap = tadd(c, a, IF(3.14159265358979f)), am = tadd(c, a, IF(-3.14159265358979f));
    mo left = tsel(c, EU_CMOD_GE, y, IF(0.0f), ap, am);
    mo vert = tsel(c, EU_CMOD_G, y, IF(0.0f), IF(1.5707963267948966f), IF(-1.5707963267948966f));
    vert = tsel(c, EU_CMOD_Z, y, IF(0.0f), IF(0.0f), vert);
    mo r = tsel(c, EU_CMOD_L, x, IF(0.0f), left, vert);
    return tsel(c, EU_CMOD_G, x, IF(0.0f), a, r);
}
static void int_div(comp *c, int fn, mo d, mo a, mo b)      /* the integer divider takes 8 lanes */
{
    for (int h = 0; h < c->P; h++) { mi *i = emit(c, EU_MATH, off(d, h), off(a, h), off(b, h)); i->fn = (u8)fn; i->exec = 8; i->qtr = (u8)h; }
}
static mo sel_floor(comp *c, mo x) { return tun(c, EU_RNDD, x); }

static mo m_det2(comp *c, mo a, mo b, mo d, mo e) { return tmad(c, tmul(c, a, e), neg(b), d); }       /* a * e - b * d */
static void matrix_inst(comp *c, const ir_inst *q)
{
    int n = q->imm;
    mo m[4][4], out[4][4], det;                       /* m[col][row] */
    for (int i = 0; i < n; i++) for (int r = 0; r < n; r++) m[i][r] = rd(c, q->src[0] + i, r, EU_F);
    if (n == 2) {
        det = m_det2(c, m[0][0], m[1][0], m[0][1], m[1][1]);
        out[0][0] = m[1][1]; out[0][1] = neg(m[0][1]); out[1][0] = neg(m[1][0]); out[1][1] = m[0][0];
    } else if (n == 3) {
        for (int i = 0; i < 3; i++) for (int r = 0; r < 3; r++) {           /* out[col i][row r] = cofactor(col r, row i) */
            int c1 = (r + 1) % 3, c2 = (r + 2) % 3, r1 = (i + 1) % 3, r2 = (i + 2) % 3;
            out[i][r] = m_det2(c, m[c1][r1], m[c1][r2], m[c2][r1], m[c2][r2]);
        }
        det = tmad(c, tmad(c, tmul(c, m[0][0], out[0][0]), m[1][0], out[0][1]), m[2][0], out[0][2]);
    } else if (n == 4) {
        #define E(r, k) m[k][r]
        mo s[6], t[6];
        static const u8 pr[6][2] = { { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 2 }, { 1, 3 }, { 2, 3 } };
        for (int i = 0; i < 6; i++) {                 /* 2x2 minors of rows 0,1 (s) and rows 2,3 (t) by column pair */
            s[i] = m_det2(c, E(0, pr[i][0]), E(0, pr[i][1]), E(1, pr[i][0]), E(1, pr[i][1]));
            t[i] = m_det2(c, E(2, pr[i][0]), E(2, pr[i][1]), E(3, pr[i][0]), E(3, pr[i][1]));
        }
        det = tmad(c, tmul(c, s[0], t[5]), neg(s[1]), t[4]); det = tmad(c, det, s[2], t[3]); det = tmad(c, det, s[3], t[2]);
        det = tmad(c, det, neg(s[4]), t[1]); det = tmad(c, det, s[5], t[0]);
        #define C3(a, x, b, y, d, z) tmad(c, tmad(c, tmul(c, a, x), neg(b), y), d, z)
        #define N3(a, x, b, y, d, z) neg(C3(a, x, b, y, d, z))
        /* out[column][row] of the adjugate */
        out[0][0] = C3(E(1, 1), t[5], E(1, 2), t[4], E(1, 3), t[3]); out[1][0] = N3(E(0, 1), t[5], E(0, 2), t[4], E(0, 3), t[3]);
        out[2][0] = C3(E(3, 1), s[5], E(3, 2), s[4], E(3, 3), s[3]); out[3][0] = N3(E(2, 1), s[5], E(2, 2), s[4], E(2, 3), s[3]);
        out[0][1] = N3(E(1, 0), t[5], E(1, 2), t[2], E(1, 3), t[1]); out[1][1] = C3(E(0, 0), t[5], E(0, 2), t[2], E(0, 3), t[1]);
        out[2][1] = N3(E(3, 0), s[5], E(3, 2), s[2], E(3, 3), s[1]); out[3][1] = C3(E(2, 0), s[5], E(2, 2), s[2], E(2, 3), s[1]);
        out[0][2] = C3(E(1, 0), t[4], E(1, 1), t[2], E(1, 3), t[0]); out[1][2] = N3(E(0, 0), t[4], E(0, 1), t[2], E(0, 3), t[0]);
        out[2][2] = C3(E(3, 0), s[4], E(3, 1), s[2], E(3, 3), s[0]); out[3][2] = N3(E(2, 0), s[4], E(2, 1), s[2], E(2, 3), s[0]);
        out[0][3] = N3(E(1, 0), t[3], E(1, 1), t[1], E(1, 2), t[0]); out[1][3] = C3(E(0, 0), t[3], E(0, 1), t[1], E(0, 2), t[0]);
        out[2][3] = N3(E(3, 0), s[3], E(3, 1), s[1], E(3, 2), s[0]); out[3][3] = C3(E(2, 0), s[3], E(2, 1), s[1], E(2, 2), s[0]);
        #undef E
        #undef C3
        #undef N3
    } else { refuse(c, "a matrix size"); return; }
    if (q->op == IR_MATDET) { un(c, EU_MOV, wreg(c, q->dst, 0, EU_F), det); return; }
    mo inv = tsel(c, EU_CMOD_Z, det, IF(0.0f), IF(0.0f), tmath(c, EU_MATH_INV, det, NONE)), res[4][4];
    for (int i = 0; i < n; i++) for (int r = 0; r < n; r++) res[i][r] = tmul(c, out[i][r], inv);
    for (int i = 0; i < n; i++) for (int r = 0; r < n; r++) un(c, EU_MOV, wreg(c, q->dst + i, r, EU_F), res[i][r]);
}

static mo clamp_index(comp *c, const ir_inst *q, int lo_only)
{
    mo i = to_int(c, src(c, q, 0, 0, EU_F));
    if (lo_only) return i;
    mo a = T(c, EU_D), b = T(c, EU_D);
    minmax(c, 1, a, i, ID(0)); minmax(c, 0, b, a, ID(q->imm2 - 1));
    return b;
}

static void derivative(comp *c, mo d, mo x, int y)
{
    if (!c->fs) { un(c, EU_MOV, d, IF(0.0f)); return; }
    mo g = T(c, EU_F);                                /* a plain register: regions need one */
    un(c, EU_MOV, g, x)->nomask = 1;                 /* also in lanes that are off: the quad's other pixels */
    if (!y) { emit(c, EU_ADD, d, region(g, 4, 2, 1, 0), neg(region(g, 0, 2, 1, 0))); return; }       /* <2;2,0>: lanes 1,1,3,3 - 0,0,2,2 */
    mo t = T(c, EU_F);
    for (int k = 0; k < c->w; k += 4) {               /* a pair of rows at a time: <0;2,1>: 2,3,2,3 - 0,1,0,1 */
        int r = k / 8, b = (k % 8) * 4;
        mo td = off(t, r); td.sub = (u8)b;
        mi *i = emit(c, EU_ADD, td, region(off(g, r), b + 8, 0, 1, 1), neg(region(off(g, r), b, 0, 1, 1)));
        i->exec = 4; i->nomask = 1;
    }
    un(c, EU_MOV, d, t);
}

static void data_inst(comp *c, const ir_inst *q)
{
    int op = q->op;
    if (op == IR_NOP) return;
    if (op >= IR_TEX && op <= IR_TXS) { tex_inst(c, q); return; }
    if (op == IR_MATINV || op == IR_MATDET) { matrix_inst(c, q); return; }
    if (op == IR_LDU) {
        mo i = clamp_index(c, q, 0), t = i;
        if (q->imm3 > 1) { t = T(c, EU_D); bin(c, EU_MUL, t, i, ID(q->imm3)); }
        mo a = T(c, EU_D);
        bin(c, EU_ADD, a, t, ID(q->imm));
        mo r = load_uniform(c, a);
        for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) out_mov(c, q, k, off(r, k * c->P));
        return;
    }
    if (op == IR_LDA || op == IR_STA) {               /* arrays live in registers: compare the index with each element */
        if (q->imm2 > 64) { refuse(c, "a run-time index into an array of more than 64 registers"); return; }
        mo ix = clamp_index(c, q, op == IR_STA);
        if (op == IR_LDA) {
            mo t[4];
            for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) { t[k] = T(c, EU_UD); emit(c, EU_MOV, t[k], rd(c, q->imm, k, EU_UD), NONE); }
            for (int e = 1; e < q->imm2; e++) {
                cmp(c, EU_CMOD_Z, NUL(EU_D), ix, ID(e), 0);
                for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) { mo n = T(c, EU_UD); sel(c, n, rd(c, q->imm + e * q->imm3, k, EU_UD), t[k], 1); t[k] = n; }
            }
            for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) out_mov(c, q, k, t[k]);
        } else {
            mo v[4];
            for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) { mo o = src(c, q, 1, k, EU_F); if (!o.neg && !o.abs) o.type = EU_UD; v[k] = T(c, o.type); un(c, EU_MOV, v[k], o); }
            for (int e = 0; e < q->imm2; e++) {
                cmp(c, EU_CMOD_Z, NUL(EU_D), ix, ID(e), 0);
                for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) emit(c, EU_MOV, wreg(c, q->imm + e * q->imm3, k, EU_UD), ty(v[k], EU_UD), NONE)->pred = 1;
            }
        }
        return;
    }
    /* reductions: one value for every component */
    if (op >= IR_DP2 && op <= IR_EQ4) {
        mo r;
        if (op <= IR_DP4) {
            int n = op - IR_DP2 + 2;
            r = tmul(c, src(c, q, 0, 0, EU_F), src(c, q, 1, 0, EU_F));
            for (int k = 1; k < n; k++) r = tmad(c, r, src(c, q, 0, k, EU_F), src(c, q, 1, k, EU_F));
        } else {
            int g = (op - IR_ANY2) / 3, n = (op - IR_ANY2) % 3 + 2;         /* 0 any, 1 all, 2 equal */
            mo a = NONE;
            for (int k = 0; k < n; k++) {
                mo b = g == 2 ? tcmp(c, EU_CMOD_Z, src(c, q, 0, k, EU_F), src(c, q, 1, k, EU_F)) : tcmp(c, EU_CMOD_NZ, src(c, q, 0, k, EU_F), IF(0.0f));
                if (!k) a = b; else { mo t = T(c, EU_UD); bin(c, g == 0 ? EU_OR : EU_AND, t, a, b); a = t; }
            }
            r = T(c, EU_UD); bin(c, EU_AND, r, a, IU(0x3F800000u)); r = ty(r, EU_F);
        }
        for (int k = 0; k < 4; k++) if (q->wmask & (1 << k)) out_mov(c, q, k, r);
        return;
    }
    /* per component: a component read after it was written needs temporaries */
    int nsrc = 3, conflict = 0;
    for (int k = 0; k < nsrc; k++) if (q->src[k] == q->dst)
        for (int e = 0; e < 4; e++) if (q->wmask & (1 << e)) { int r = SWZ(q->swz[k], e); if (r < e && (q->wmask & (1 << r))) conflict = 1; }
    mo tmp[4];
    for (int e = 0; e < 4; e++) {
        if (!(q->wmask & (1 << e))) continue;
        mo d = conflict ? T(c, EU_F) : wreg(c, q->dst, e, EU_F), di = ty(d, EU_D), du = ty(d, EU_UD);
        tmp[e] = d;
        #define S(k) src(c, q, k, e, EU_F)
        #define SI(k) src(c, q, k, e, EU_D)
        #define SU(k) src(c, q, k, e, EU_UD)
        #define BOOLF(m) bin(c, EU_AND, du, m, IU(0x3F800000u))
        int plain = !(q->mod & (MOD_NEG(0) | MOD_ABS(0) | MOD_NEG(1) | MOD_ABS(1) | MOD_NEG(2) | MOD_ABS(2) | MOD_SAT));
        switch (op) {
        case IR_MOV: if (plain) un(c, EU_MOV, du, SU(0)); else un(c, EU_MOV, d, S(0)); break;
        case IR_ADD: bin(c, EU_ADD, d, S(0), S(1)); break;
        case IR_MUL: bin(c, EU_MUL, d, S(0), S(1)); break;
        case IR_DIV: math(c, EU_MATH_FDIV, d, S(0), S(1)); break;
        case IR_MAD: mad(c, d, S(2), S(0), S(1)); break;
        case IR_MIN: minmax(c, 0, d, S(0), S(1)); break;
        case IR_MAX: minmax(c, 1, d, S(0), S(1)); break;
        case IR_FLOOR: un(c, EU_RNDD, d, S(0)); break;
        case IR_CEIL: { mo t = tun(c, EU_RNDD, neg(S(0))); un(c, EU_MOV, d, neg(t)); break; }
        case IR_FRACT: un(c, EU_FRC, d, S(0)); break;
        case IR_TRUNC: un(c, EU_RNDZ, d, S(0)); break;
        case IR_ROUND: un(c, EU_RNDD, d, tadd(c, S(0), IF(0.5f))); break;
        case IR_ROUNDEVEN: un(c, EU_RNDE, d, S(0)); break;
        case IR_SIGN: {
            mo a = T(c, EU_UD), b = T(c, EU_UD);
            bin(c, EU_AND, a, tcmp(c, EU_CMOD_G, S(0), IF(0.0f)), IU(0x3F800000u)); bin(c, EU_AND, b, tcmp(c, EU_CMOD_L, S(0), IF(0.0f)), IU(0x3F800000u));
            bin(c, EU_ADD, d, ty(a, EU_F), neg(ty(b, EU_F))); break;
        }
        case IR_MOD: { mo f = sel_floor(c, tmath(c, EU_MATH_FDIV, S(0), S(1))); mad(c, d, S(0), neg(S(1)), f); break; }
        case IR_RCP: math(c, EU_MATH_INV, d, S(0), NONE); break;
        case IR_RSQ: math(c, EU_MATH_RSQ, d, S(0), NONE); break;
        case IR_SQRT: math(c, EU_MATH_SQRT, d, S(0), NONE); break;
        case IR_EXP2: math(c, EU_MATH_EXP, d, S(0), NONE); break;
        case IR_LOG2: math(c, EU_MATH_LOG, d, S(0), NONE); break;
        case IR_POW: math(c, EU_MATH_POW, d, S(0), S(1)); break;
        case IR_EXP: math(c, EU_MATH_EXP, d, tmul(c, S(0), IF(1.44269504088896f)), NONE); break;
        case IR_LOG: { mo t = tmath(c, EU_MATH_LOG, S(0), NONE); bin(c, EU_MUL, d, t, IF(0.69314718055995f)); break; }
        case IR_SIN: math(c, EU_MATH_SIN, d, S(0), NONE); break;
        case IR_COS: math(c, EU_MATH_COS, d, S(0), NONE); break;
        case IR_TAN: { mo a = tmath(c, EU_MATH_SIN, S(0), NONE), b = tmath(c, EU_MATH_COS, S(0), NONE); math(c, EU_MATH_FDIV, d, a, b); break; }
        case IR_ATAN: un(c, EU_MOV, d, atan_(c, tadd(c, S(0), IF(0.0f)))); break;
        case IR_ATAN2: un(c, EU_MOV, d, atan2_(c, S(0), S(1))); break;
        case IR_ASIN: case IR_ACOS: {
            mo x = S(0), z = tmad(c, IF(1.0f), neg(x), x), k = T(c, EU_F);
            minmax(c, 1, k, z, IF(0.0f));
            mo r = tmath(c, EU_MATH_SQRT, k, NONE);
            un(c, EU_MOV, d, op == IR_ASIN ? atan2_(c, x, r) : atan2_(c, r, x)); break;
        }
        case IR_LRP: { mo t = tadd(c, S(1), neg(S(2))); mad(c, d, S(2), S(0), t); break; }
        case IR_CLAMP: { mo t = T(c, EU_F); minmax(c, 1, t, S(0), S(1)); minmax(c, 0, d, t, S(2)); break; }
        case IR_STEP: BOOLF(tcmp(c, EU_CMOD_GE, S(1), S(0))); break;
        case IR_SSTEP: {
            mo t = T(c, EU_F);
            mo a = tadd(c, S(2), neg(S(0))), b = tadd(c, S(1), neg(S(0)));
            math(c, EU_MATH_FDIV, t, a, b)->sat = 1;
            mo k = tmad(c, IF(3.0f), t, IF(-2.0f)); bin(c, EU_MUL, d, tmul(c, t, t), k); break;
        }
        case IR_IDIV: case IR_IMOD: {
            mo a = to_int(c, S(0)), b = to_int(c, S(1)), r = T(c, EU_D);
            int_div(c, op == IR_IDIV ? EU_MATH_IQOT : EU_MATH_IREM, r, a, b); un(c, EU_MOV, d, r); break;
        }
        case IR_BAND: case IR_BOR: case IR_BXOR: case IR_SHL: case IR_SHR: {
            static const u8 o[] = { EU_AND, EU_OR, EU_XOR, 0, EU_SHL, EU_ASR };
            mo a = to_int(c, S(0)), b = to_int(c, S(1)), r = T(c, EU_D);
            bin(c, o[op - IR_BAND], r, a, b); un(c, EU_MOV, d, r); break;
        }
        case IR_BNOT: { mo a = to_int(c, S(0)), r = T(c, EU_D); un(c, EU_NOT, r, a); un(c, EU_MOV, d, r); break; }
        case IR_SLT: BOOLF(tcmp(c, EU_CMOD_L, S(0), S(1))); break;
        case IR_SLE: BOOLF(tcmp(c, EU_CMOD_LE, S(0), S(1))); break;
        case IR_SGT: BOOLF(tcmp(c, EU_CMOD_G, S(0), S(1))); break;
        case IR_SGE: BOOLF(tcmp(c, EU_CMOD_GE, S(0), S(1))); break;
        case IR_SEQ: BOOLF(tcmp(c, EU_CMOD_Z, S(0), S(1))); break;
        case IR_SNE: BOOLF(tcmp(c, EU_CMOD_NZ, S(0), S(1))); break;
        case IR_AND: case IR_OR: case IR_XOR: {
            mo a = tcmp(c, EU_CMOD_NZ, S(0), IF(0.0f)), b = tcmp(c, EU_CMOD_NZ, S(1), IF(0.0f)), t = T(c, EU_UD);
            bin(c, op == IR_AND ? EU_AND : op == IR_OR ? EU_OR : EU_XOR, t, a, b); BOOLF(t); break;
        }
        case IR_NOT: BOOLF(tcmp(c, EU_CMOD_Z, S(0), IF(0.0f))); break;
        case IR_SEL: cmp(c, EU_CMOD_NZ, NUL(EU_F), S(0), IF(0.0f), 0);
                     if (q->mod & ~(MOD_NEG(0) | MOD_ABS(0))) sel(c, d, S(1), S(2), 1); else sel(c, du, SU(1), SU(2), 1);
                     break;
        case IR_ISNAN: { mo x = no_imm(c, S(0)); BOOLF(tcmp(c, EU_CMOD_NZ, x, x)); break; }
        case IR_ISINF: { mo t = T(c, EU_UD); bin(c, EU_AND, t, rd(c, q->src[0], SWZ(q->swz[0], e), EU_UD), IU(0x7FFFFFFFu)); BOOLF(tcmp(c, EU_CMOD_Z, t, IU(0x7F800000u))); break; }
        case IR_DDX: derivative(c, d, S(0), 0); break;
        case IR_DDY: derivative(c, d, S(0), 1); break;
        /* raw 32-bit integers and masks */
        case IR_IADD: bin(c, EU_ADD, di, SI(0), SI(1)); break;
        case IR_ISUB: bin(c, EU_ADD, di, SI(0), neg(SI(1))); break;
        case IR_IMUL: bin(c, EU_MUL, di, SI(0), SI(1)); break;
        case IR_INEG: un(c, EU_MOV, di, neg(SI(0))); break;
        case IR_IMIN: minmax(c, 0, di, SI(0), SI(1)); break;
        case IR_IMAX: minmax(c, 1, di, SI(0), SI(1)); break;
        case IR_UMIN: minmax(c, 0, du, SU(0), SU(1)); break;
        case IR_UMAX: minmax(c, 1, du, SU(0), SU(1)); break;
        case IR_IAND: bin(c, EU_AND, du, SU(0), SU(1)); break;
        case IR_IOR: bin(c, EU_OR, du, SU(0), SU(1)); break;
        case IR_IXOR: bin(c, EU_XOR, du, SU(0), SU(1)); break;
        case IR_INOT: un(c, EU_NOT, du, SU(0)); break;
        case IR_ISHL: bin(c, EU_SHL, du, SU(0), SU(1)); break;
        case IR_ISHR: bin(c, EU_ASR, di, SI(0), SI(1)); break;
        case IR_USHR: bin(c, EU_SHR, du, SU(0), SU(1)); break;
        case IR_ILT: cmp(c, EU_CMOD_L, di, SI(0), SI(1), 0); break;
        case IR_IGE: cmp(c, EU_CMOD_GE, di, SI(0), SI(1), 0); break;
        case IR_IEQ: cmp(c, EU_CMOD_Z, di, SI(0), SI(1), 0); break;
        case IR_INE: cmp(c, EU_CMOD_NZ, di, SI(0), SI(1), 0); break;
        case IR_ULT: cmp(c, EU_CMOD_L, du, SU(0), SU(1), 0); break;
        case IR_UGE: cmp(c, EU_CMOD_GE, du, SU(0), SU(1), 0); break;
        case IR_FLT: cmp(c, EU_CMOD_L, d, S(0), S(1), 0); break;
        case IR_FGE: cmp(c, EU_CMOD_GE, d, S(0), S(1), 0); break;
        case IR_FEQ: cmp(c, EU_CMOD_Z, d, S(0), S(1), 0); break;
        case IR_FNE: cmp(c, EU_CMOD_NZ, d, S(0), S(1), 0); break;
        case IR_ITOF: un(c, EU_MOV, d, no_imm(c, SI(0))); break;
        case IR_UTOF: un(c, EU_MOV, d, no_imm(c, SU(0))); break;
        case IR_FTOI: un(c, EU_MOV, di, no_imm(c, S(0))); break;
        case IR_FTOU: un(c, EU_MOV, du, no_imm(c, S(0))); break;
        case IR_MOVC: cmp(c, EU_CMOD_NZ, NUL(EU_D), SI(0), ID(0), 0);
                      if (q->mod & ~(MOD_NEG(0) | MOD_ABS(0))) sel(c, d, S(1), S(2), 1); else sel(c, du, SU(1), SU(2), 1);
                      break;
        default: refuse(c, "an IR instruction without a translation"); return;
        }
        if (q->mod & MOD_SAT) {
            mi *l = &c->m[c->nm - 1];
            int o = l->op;
            if (l->d.k == K_V && l->d.v == d.v && l->d.type == EU_F && (o == EU_MOV || o == EU_ADD || o == EU_MUL || o == EU_MAD || o == EU_MATH || o == EU_FRC || o == EU_RNDD || o == EU_RNDE || o == EU_RNDZ)) l->sat = 1;
            else emit(c, EU_MOV, d, d, NONE)->sat = 1;
        }
    }
    if (conflict) for (int e = 0; e < 4; e++) if (q->wmask & (1 << e)) emit(c, EU_MOV, wreg(c, q->dst, e, EU_UD), ty(tmp[e], EU_UD), NONE);
}

static void body(comp *c)
{
    const ir_prog *p = c->p;
    for (int pc = 0, d = 0; pc < p->ncode; pc++) {       /* a return outside every function ends the program: the whole of it is a scope */
        int op = p->code[pc].op;
        d += (op == IR_FUNC) - (op == IR_ENDFUNC);
        if (op == IR_RET && d == 0) { open_scope(c, SC_FUNC); break; }
    }
    for (int pc = 0; pc < p->ncode && !c->bad; pc++) {
        const ir_inst *q = &p->code[pc];
        switch (q->op) {
        case IR_IF: cmp(c, EU_CMOD_NZ, NUL(EU_F), src(c, q, 0, 0, EU_F), IF(0.0f), 0); emit(c, EU_IF, NONE, NONE, NONE)->pred = 1; break;
        case IR_ELSE: emit(c, EU_ELSE, NONE, NONE, NONE); break;
        case IR_ENDIF: emit(c, EU_ENDIF, NONE, NONE, NONE); break;
        case IR_LOOP: open_scope(c, SC_LOOP); if (block_has(p, pc, IR_CONT)) open_scope(c, SC_CONT); break;
        case IR_CONTJOIN: if (c->nsc && c->sc[c->nsc - 1].kind == SC_CONT) close_scope(c, 1); break;
        case IR_ENDLOOP: if (c->nsc && c->sc[c->nsc - 1].kind == SC_CONT) close_scope(c, 1); close_scope(c, 0); break;
        case IR_BRK: { int t = find_scope(c, SC_LOOP); if (t >= 0) scope_exit(c, t, 0); break; }
        case IR_BRKIF: { int t = find_scope(c, SC_LOOP); if (t >= 0) { cmp(c, EU_CMOD_Z, NUL(EU_F), src(c, q, 0, 0, EU_F), IF(0.0f), 0); scope_exit(c, t, 1); } break; }
        case IR_CONT: { int t = find_scope(c, SC_CONT); if (t >= 0) scope_exit(c, t, 0); break; }
        case IR_FUNC: if (block_has(p, pc, IR_RET)) open_scope(c, SC_FUNC); break;
        case IR_ENDFUNC: {                               /* was it opened? the matching FUNC */
            int depth = 0, k = pc;
            for (; k >= 0; k--) { if (p->code[k].op == IR_ENDFUNC) depth++; else if (p->code[k].op == IR_FUNC && !--depth) break; }
            if (k >= 0 && block_has(p, k, IR_RET)) close_scope(c, 1);
            break;
        }
        case IR_RET: { int t = find_scope(c, SC_FUNC); if (t >= 0) scope_exit(c, t, 0); break; }
        case IR_KILL: { mo z = scalar(G(0, EU_D), 0); mi *i = cmp(c, EU_CMOD_NZ, NUL(EU_D), z, z, 1); i->pred = 1; kill_leave(c); break; }
        case IR_KILLIF: { mi *i = cmp(c, EU_CMOD_Z, NUL(EU_F), src(c, q, 0, 0, EU_F), IF(0.0f), 1); i->pred = 1; kill_leave(c); break; }
        default: data_inst(c, q);
        }
    }
    while (c->nsc > 0) close_scope(c, 1);
}

/* ==== register allocation ================================================ */
static void ref(comp *c, const mo *o, int pos, int write, int partial)
{
    if (o->k != K_V) return;
    vreg *v = &c->v[o->v];
    if (v->first < 0) { v->first = pos; v->first_read = !write || partial; }
    v->last = pos; v->refs++;
}
/* Live intervals in instruction order. A lane that is switched off keeps its registers, so three rules make them safe:
 * a register with references inside and outside a loop lives through the whole loop (lanes that left keep theirs);
 * a register used only inside a loop needs the whole loop if it can carry a value around it: it is read first, or written
 * first under a condition and used after that block; one-trip "loops" never go back and need neither. */
static void intervals(comp *c)
{
    int *loop = malloc(sizeof(int) * (size_t)(c->nm + 1) * 2), nl = 0, *bend = malloc(sizeof(int) * (size_t)(c->nm + 1)), end[128], sp = 0;
    for (int i = 0; i < c->nv; i++) { c->v[i].first = -1; c->v[i].last = -1; c->v[i].refs = 0; c->v[i].first_read = 0; }
    end[0] = c->nm;
    for (int i = c->nm - 1; i >= 0; i--) {             /* bend[i]: where the innermost IF / ELSE block around i ends */
        int op = c->m[i].op;
        if (op == EU_ELSE && sp) end[sp] = i;
        else if (op == EU_IF && sp) sp--;
        bend[i] = end[sp];
        if (op == EU_ENDIF && sp < 127) end[++sp] = i;
    }
    for (int i = 0; i < c->nm; i++) {
        mi *m = &c->m[i];
        if (m->op == EU_WHILE && !m->fake) { loop[nl * 2] = m->match; loop[nl * 2 + 1] = i; nl++; }
        for (int k = 0; k < 3; k++) ref(c, &m->s[k], i, 0, 0);
        ref(c, &m->d, i, 1, m->pred && m->op != EU_SEL);
    }
    for (int l = 0; l < nl; l++) {                     /* inner loops end first */
        int a = loop[l * 2], b = loop[l * 2 + 1];
        for (int i = 0; i < c->nv; i++) {
            vreg *v = &c->v[i];
            if (v->first < 0 || v->last < a || v->first > b) continue;
            if (v->first > a && v->last < b && !v->first_read && (bend[v->first] >= b || v->last <= bend[v->first])) continue;
            if (v->first > a) v->first = a;
            if (v->last < b) v->last = b;
        }
    }
    for (int i = 0; i < c->nv; i++) if (c->v[i].fix >= 0) { c->v[i].first = -1; if (c->v[i].refs == 0) c->v[i].last = -2; }
    free(loop); free(bend);
}
/* returns 1, or 0 with *spill = the register to spill (-1: nothing to spill) */
static int allocate(comp *c, int *spill)
{
    int end[128], who[128], n = 0;                     /* end[g]: last position GRF g is taken */
    int *ord = malloc(sizeof(int) * (size_t)(c->nv + 1));
    for (int g = 0; g < 128; g++) { end[g] = -1; who[g] = -1; }
    for (int g = 0; g < c->nfixed; g++) end[g] = 1 << 30;
    int top = c->limit ? c->limit : 127;
    for (int i = 0; i < c->nv; i++) {
        vreg *v = &c->v[i];
        if (v->fix >= 0) { v->phys = v->fix; for (int g = 0; g < v->size; g++) if (v->last >= 0) { end[v->fix + g] = v->last; who[v->fix + g] = i; } }
        else if (v->first >= 0) ord[n++] = i;
    }
    for (int i = 1; i < n; i++) {                      /* by start; nearly sorted already */
        int x = ord[i], j = i;
        for (; j > 0 && c->v[ord[j - 1]].first > c->v[x].first; j--) ord[j] = ord[j - 1];
        ord[j] = x;
    }
    int ok = 1;
    for (int k = 0; k < n && ok; k++) {
        vreg *v = &c->v[ord[k]];
        int g = -1;
        if (v->high) { for (int b = 128 - v->size; b >= 112 && g < 0; b--) { int f = 1; for (int j = 0; j < v->size; j++) if (end[b + j] >= v->first) f = 0; if (f) g = b; } }
        else for (int b = c->nfixed; b + v->size <= top && g < 0; b++) { int f = 1; for (int j = 0; j < v->size; j++) if (end[b + j] >= v->first) { f = 0; b += j; break; } if (f) g = b; }
        if (g >= 0) { v->phys = (s16)g; for (int j = 0; j < v->size; j++) { end[g + j] = v->last; who[g + j] = ord[k]; } continue; }
        /* no room: spill the value that is live here, used least for the space it holds longest */
        ok = 0; *spill = -1;
        float best = 0;
        for (int b = c->nfixed; b < 128; b++) {
            int i = who[b];
            if (i < 0 || end[b] < v->first) continue;
            vreg *x = &c->v[i];
            if (x->nospill || x->fix >= 0 || x->slot >= 0) continue;
            float w = (float)(x->last - x->first) / (float)(x->refs + 1);
            if (w > best) { best = w; *spill = i; }
        }
        if (!v->nospill && v->slot < 0 && (float)(v->last - v->first) / (float)(v->refs + 1) > best) *spill = ord[k];
    }
    free(ord);
    return ok;
}

/* scratch block messages: header g0 (its dword 5 holds the thread's scratch pointer), the offset in GRFs in the descriptor */
static void rewrite_spill(comp *c, int s)
{
    mi *old = c->m; int n = c->nm, slot = c->scratch;
    c->v[s].slot = slot; c->scratch += c->P;
    c->m = NULL; c->nm = c->cm = 0;
    int *at = malloc(sizeof(int) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        mi m = old[i];
        at[i] = c->nm;
        int rdm = 0, wr = m.d.k == K_V && m.d.v == s;
        for (int k = 0; k < 3; k++) rdm |= m.s[k].k == K_V && m.s[k].v == s;
        int t = -1;
        if (rdm || wr) {
            t = newv(c, c->P); c->v[t].nospill = 1;     /* a write only reaches the active lanes: the others' values are fetched first */
            mi *f = send(c, EU_SEND, SFID_DATA, V(t, EU_UW), G(0, EU_UD), 1u << 25 | 1u << 20 | 1u << 19 | 1u << 18 | (u32)slot);
            f->exec = 8; f->nomask = 1; at[i] = f - c->m; c->s->k8.nspill++;
            for (int k = 0; k < 3; k++) if (m.s[k].k == K_V && m.s[k].v == s) m.s[k].v = (s16)t;
            if (wr) m.d.v = (s16)t;
        }
        mi *e = emit(c, m.op, NONE, NONE, NONE); *e = m;
        if (m.op == EU_WHILE) c->m[c->nm - 1].match = at[m.match];
        if (wr) {
            mo pl = V(newv(c, 2), EU_UD); c->v[pl.v].nospill = 1;
            mi *a = emit(c, EU_MOV, pl, G(0, EU_UD), NONE); a->exec = 8; a->nomask = 1;
            a = emit(c, EU_MOV, off(pl, 1), V(t, EU_UD), NONE); a->exec = 8; a->nomask = 1;
            a = send(c, EU_SEND, SFID_DATA, NUL(EU_UD), pl, 2u << 25 | 1u << 19 | 1u << 18 | 1u << 17 | (u32)slot); a->exec = 8; a->nomask = 1;
            c->s->k8.nspill++;
        }
    }
    free(old); free(at);
}

/* ==== encoding =========================================================== */
static const u8 exec_code[17] = { [1] = 0, [2] = 1, [4] = 2, [8] = 3, [16] = 4 };
static int grf_of(comp *c, const mo *o) { return (o->k == K_G ? o->v : c->v[o->v].phys) + o->off; }
static int src_file(const mo *o) { return o->k == K_IMM ? EU_FILE_IMM : (o->k == K_V || o->k == K_G) ? EU_GRF : EU_ARF; }
static u32 src_bits(comp *c, const mo *o, int exec)     /* subreg 4:0, reg 12:5, abs 13, neg 14, hstride 17:16, width 20:18, vstride 24:21 */
{
    int nr = o->k == K_V || o->k == K_G ? grf_of(c, o) : o->k == K_FLAG ? 0x30 : 0, vs = o->vs, w = o->w, hs = o->hs;
    if (exec == 1) vs = w = hs = 0;
    return (u32)o->sub | (u32)nr << 5 | (u32)o->abs << 13 | (u32)o->neg << 14 | (u32)hs << 16 | (u32)w << 18 | (u32)vs << 21;
}
static void encode(comp *c, const mi *m, u32 *o)
{
    memset(o, 0, 16);
    int e = m->exec;
    o[0] = m->op | (u32)m->qtr << 12 | (u32)(m->pred ? 1 : 0) << 16 | (u32)(m->pred == 2) << 20 | (u32)exec_code[e] << 21 | (u32)m->cond << 24 | (u32)m->sat << 31;
    o[1] = (u32)m->flag | (u32)m->nomask << 2;
    if (m->op == EU_MAD) {                              /* three sources: align16 form */
        static const u8 t3[] = { [EU_F] = 0, [EU_D] = 1, [EU_UD] = 2 };
        o[0] |= 1u << 8;
        u64 hi = 0;
        for (int k = 0; k < 3; k++) {
            const mo *s = &m->s[k];
            int rep = s->w == 0, sh = k * 21;            /* rep 0, swizzle 8:1, subreg (dwords) 11:9, reg 19:12 of each 21-bit field */
            hi |= (u64)((u32)rep | 0xE4u << 1 | (u32)(s->sub / 4) << 9 | (u32)grf_of(c, s) << 12) << sh;
            o[1] |= (u32)s->abs << (5 + 2 * k) | (u32)s->neg << (6 + 2 * k);
        }
        o[1] |= (u32)t3[m->s[0].type] << 11 | (u32)t3[m->d.type] << 14 | 0xFu << 17 | (u32)grf_of(c, &m->d) << 24;
        o[2] = (u32)hi; o[3] = (u32)(hi >> 32);
        return;
    }
    if (m->op == EU_IF || m->op == EU_ELSE || m->op == EU_ENDIF || m->op == EU_WHILE || m->op == EU_BREAK) {
        o[1] |= 1u << 29;
        if (m->op == EU_ENDIF || m->op == EU_WHILE) { o[2] |= (u32)EU_FILE_IMM << 25 | (u32)EU_D << 27; return; }
        o[1] |= EU_FILE_IMM << 9 | EU_D << 11;       /* null:D, an immediate; JIP in dword 3, UIP in dword 2 (patched) */
        return;
    }
    if (m->op == EU_MATH || m->op == EU_SEND || m->op == EU_SENDC) o[0] |= (u32)m->fn << 24;
    /* destination */
    const mo *d = &m->d;
    int dn = d->k == K_V || d->k == K_G ? grf_of(c, d) : d->k == K_FLAG ? 0x30 : 0, dfile = d->k == K_V || d->k == K_G ? EU_GRF : EU_ARF;
    int dtype = d->k == K_NONE ? EU_UD : d->type;
    o[1] |= (u32)dfile << 3 | (u32)dtype << 5 | (u32)d->sub << 16 | (u32)dn << 21 | 1u << 29;
    const mo *a = &m->s[0], *b = &m->s[1];
    o[1] |= (u32)src_file(a) << 9 | (u32)a->type << 11;
    if (m->op == EU_SEND || m->op == EU_SENDC) {
        o[2] = src_bits(c, a, 8) | (u32)EU_FILE_IMM << 25 | (u32)EU_UD << 27;
        o[3] = m->desc | (u32)m->eot << 31;
        return;
    }
    if (a->k == K_IMM) {
        o[3] = a->type == EU_UW ? a->imm | a->imm << 16 : a->imm;
        return;
    }
    o[2] = src_bits(c, a, e);
    if (b->k == K_NONE) return;
    o[2] |= (u32)src_file(b) << 25 | (u32)b->type << 27;
    o[3] = b->k == K_IMM ? b->imm : src_bits(c, b, e);
}

static int assemble(comp *c, gen9_kernel *k)
{
    int *at = malloc(sizeof(int) * (size_t)(c->nm + 1)), n = 0;
    for (int i = 0; i < c->nm; i++) { at[i] = n; if (c->m[i].op != EU_DO) n++; }
    at[c->nm] = n;
    u32 *o = pgl_zalloc((size_t)(n + 8) * 16);         /* zeros after the end: the instruction prefetcher reads ahead */
    for (int i = 0; i < c->nm; i++) if (c->m[i].op != EU_DO) encode(c, &c->m[i], o + at[i] * 4);
    for (int i = 0; i < c->nm; i++) {
        int op = c->m[i].op, j, d = 0, jip = 0, uip = 0;
        if (op != EU_IF && op != EU_ELSE && op != EU_ENDIF && op != EU_WHILE && op != EU_BREAK) continue;
        u32 *q = o + at[i] * 4;
        if (op == EU_WHILE) { q[3] = (u32)((at[c->m[i].match] - at[i]) * 16); continue; }
        /* the end of the innermost block around i: ELSE, ENDIF, or the WHILE of a loop that began before i */
        int blk = -1, wh = -1, els = -1, endif = -1;
        for (j = i + 1; j < c->nm; j++) {
            int p = c->m[j].op;
            if (p == EU_IF) d++;
            else if (p == EU_ELSE && d == 0) { if (els < 0) els = j; if (blk < 0) blk = j; }
            else if (p == EU_ENDIF) { if (d == 0) { if (endif < 0) endif = j; if (blk < 0) blk = j; } else d--; }
            else if (p == EU_WHILE && c->m[j].match < i) { if (blk < 0 && d <= 0) blk = j; if (wh < 0) wh = j; if (op == EU_BREAK) break; }
            if ((op == EU_IF || op == EU_ELSE) && endif >= 0) break;
            if (op == EU_ENDIF && blk >= 0) break;
        }
        if (op == EU_IF) { jip = els >= 0 ? at[els] + 1 : at[endif]; uip = at[endif]; }
        else if (op == EU_ELSE) jip = uip = at[endif];
        else if (op == EU_ENDIF) jip = blk >= 0 ? at[blk] : at[i] + 1;
        else { jip = at[blk]; uip = at[wh]; }
        q[3] = (u32)((jip - at[i]) * 16);
        if (op != EU_ENDIF) q[2] = (u32)((uip - at[i]) * 16);
    }
    free(at);
    k->code = o; k->ninst = n; k->size = n * 16;
    return 1;
}

/* ==== the two stages ===================================================== */
int gen9_varying_layout(const glsl_program *gp, int back_slot[PGL_MAX_VARYING], int *point_slot)
{
    int n = gp->nvary, pt = 0;
    for (int i = 0; i < gp->nvary; i++) back_slot[i] = gp->vary[i].back >= 0 ? n++ : -1;
    for (int i = 0; i < gp->nfs_in; i++) if (gp->fs_in[i].src == PGL_FIN_POINTCOORD) pt = 1;
    *point_slot = pt ? n++ : -1;
    return n;
}

static int start(comp *c, const glsl_program *gp, gen9_shader *s, int fs, int w, int limit)
{
    const ir_prog *p = fs ? &gp->fs : &gp->vs;
    memset(c, 0, sizeof *c);
    c->gp = gp; c->p = p; c->s = s; c->fs = fs; c->w = w; c->P = w / 8; c->limit = limit; c->why = s->why; c->xreg = -1;
    c->bary = c->lbary = c->depthv = c->wv = -1;
    c->push_max = fs ? 192 : GEN9_MAX_PUSH;
    int nr = p->nregs + 8;
    c->map = malloc(sizeof(int) * (size_t)nr * 4); c->kind = malloc(sizeof(s16) * (size_t)nr); c->used = pgl_zalloc((size_t)nr);
    for (int i = 0; i < nr * 4; i++) c->map[i] = -1;
    for (int i = 0; i < nr; i++) c->kind[i] = -1;
    for (int i = 0; i < p->nubc; i++) c->kind[p->ubc[i].reg] = (s16)p->ubc[i].slot;
    for (int i = 0; i < p->nconsts; i++) c->kind[p->consts[i].reg] = (s16)(0x4000 | i);
    for (int i = 0; i < GEN9_MAX_PUSH / 8; i++) c->pushv[i] = -1;
    for (int i = 0; i < p->ncode; i++) {               /* which components are read */
        const ir_inst *q = &p->code[i];
        int comps = (q->op < IR_DP2 || (q->op >= IR_IADD && q->op <= IR_MOVC) || q->op == IR_DDX || q->op == IR_DDY) ? q->wmask : 15;
        for (int k = 0; k < 3; k++) for (int e = 0; e < 4; e++) if (comps & (1 << e)) c->used[q->src[k]] |= (u8)(1 << SWZ(q->swz[k], e));
        if (q->op == IR_LDA) for (int e = 0; e < q->imm2; e++) if (q->imm + e * q->imm3 < nr) c->used[q->imm + e * q->imm3] = 15;
        if (q->op == IR_MATINV || q->op == IR_MATDET) for (int e = 0; e < q->imm; e++) c->used[q->src[0] + e] = 15;
    }
    if (fs) for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) if (gp->color_reg[i] >= 0) c->used[gp->color_reg[i]] = 15;
    if (fs && gp->depth_reg >= 0) c->used[gp->depth_reg] = 15;
    if (!fs) {                                           /* outputs that are inputs passed through */
        if (gp->pos_reg >= 0) c->used[gp->pos_reg] = 15;
        if (gp->psize_reg >= 0) c->used[gp->psize_reg] = 15;
        for (int i = 0; i < gp->nvary; i++) { if (gp->vary[i].reg >= 0) c->used[gp->vary[i].reg] = 15; if (gp->vary[i].back >= 0) c->used[gp->vary[i].back] = 15; }
        if (gp->clipdist_reg >= 0) for (int i = 0; i < 8; i++) if (gp->clipdist_reg + i < nr) c->used[gp->clipdist_reg + i] = 15;
    }
    s->npush = 0; s->ntex = 0; s->uses_ubo = 0;
    return 1;
}

/* registers are numbered: the payload in the order the hardware delivers it, then the allocator */
static int finish(comp *c, int at, const int *setup, int nsetup, int setup_size, gen9_kernel *k)
{
    gen9_shader *s = c->s;
    k->grf_start = at;
    if (c->xreg >= 0) {                                  /* the exit-depth register starts as "nowhere" */
        mi i; memset(&i, 0, sizeof i);
        i.op = EU_MOV; i.exec = (u8)c->w; i.d = V(c->xreg, EU_D); i.s[0] = ID(0x7FFF); i.nomask = 1;
        emit(c, EU_MOV, NONE, NONE, NONE);
        memmove(c->m + 1, c->m, sizeof *c->m * (size_t)(c->nm - 1));
        c->m[0] = i;
        for (int j = 1; j < c->nm; j++) if (c->m[j].op == EU_WHILE) c->m[j].match++;
    }
    int np = (s->npush + 7) / 8;
    for (int i = 0; i < np; i++) if (c->pushv[i] >= 0) c->v[c->pushv[i]].fix = (s16)(at + i);
    at += np;
    for (int i = 0; i < nsetup; i++, at += setup_size) if (setup[i] >= 0) c->v[setup[i]].fix = (s16)at;
    int ok = 0, spill = -1;
    if (at > (c->limit ? c->limit : 120)) refuse(c, "too many inputs and uniforms for the register file");
    for (int round = 0; round < 400 && !c->bad; round++) {
        intervals(c);
        if ((ok = allocate(c, &spill))) break;
        if (c->w != 8 || spill < 0) break;              /* SIMD16: SIMD8 does the work alone */
        rewrite_spill(c, spill);
    }
    if (c->scratch * 32 > 2048 * 32) ok = 0;
    if (ok && !c->bad) { assemble(c, k); if (c->w == 8) { int b = 1024; while (c->scratch && b < c->scratch * 32) b *= 2; s->scratch = c->scratch ? b : 0; } }
    else if (!c->bad && c->w == 8) refuse(c, "the register allocator gave up");
    int r = ok && !c->bad;
    free(c->m); free(c->v); free(c->map); free(c->kind); free(c->used);
    return r;
}
static mo fixedv(comp *c, int size, int reg, int type) { int v = newv(c, size); c->v[v].fix = (s16)reg; return V(v, type); }

int gen9_compile_vs(const glsl_program *gp, gen9_shader *s, int limit)
{
    comp C, *c = &C;
    memset(s, 0, sizeof *s);
    if (gp->pos_reg < 0) { pgl_snprintf(s->why, sizeof s->why, "no gl_Position"); return 0; }
    s->ubo_bti = 0; s->tex_base = 1;
    start(c, gp, s, 0, 8, limit);
    c->nfixed = 2;                                        /* g0 header, g1 URB handles */
    int back[PGL_MAX_VARYING], pt, nvar = gen9_varying_layout(gp, back, &pt);
    if (nvar > 32) refuse(c, "more than 32 varyings");
    if (gp->nvs_in > 32) refuse(c, "more than 32 vertex attributes");
    int setup[34 * 4], ne = gp->nvs_in ? gp->nvs_in : 1;
    if (ne > 34) ne = 34;
    ne = (ne + 1) & ~1;                                   /* the read length counts pairs */
    for (int i = 0; i < ne * 4; i++) setup[i] = -1;
    for (int i = 0; i < gp->nvs_in && i < 34; i++) for (int e = 0; e < 4; e++) {
        int r = gp->vs_in[i].reg;
        if (!(c->used[r] & (1 << e))) continue;
        setup[i * 4 + e] = fixedv(c, 1, 0, EU_F).v;
        c->map[r * 4 + e] = setup[i * 4 + e];
    }
    body(c);
    /* the vertex URB entry: header (point size in dword 3), position, clip distances, varyings */
    s->clip_slots = gp->clipdist_reg >= 0 ? 2 : 0;
    int nslot = 2 + s->clip_slots + nvar;
    s->vue_slots = nslot; s->nattr = nvar; s->nelem = gp->nvs_in;
    mo slot[2 + 2 + 40][4];
    for (int i = 0; i < nslot && !c->bad; i++) for (int e = 0; e < 4; e++) slot[i][e] = e == 3 && i >= 2 + s->clip_slots ? IF(1.0f) : IF(0.0f);
    if (!c->bad) {
        slot[0][3] = gp->psize_reg >= 0 ? rd(c, gp->psize_reg, 0, EU_F) : IF(1.0f);
        for (int e = 0; e < 4; e++) slot[1][e] = rd(c, gp->pos_reg, e, EU_F);
        if (s->clip_slots) for (int e = 0; e < 8; e++) slot[2 + e / 4][e % 4] = gp->clipdist_reg + e < gp->vs.nregs ? rd(c, gp->clipdist_reg + e, 0, EU_F) : IF(0.0f);
        int b = 2 + s->clip_slots;
        for (int i = 0; i < gp->nvary; i++) for (int e = 0; e < 4; e++) {
            if (gp->vary[i].reg >= 0) slot[b + i][e] = rd(c, gp->vary[i].reg, e, EU_F);
            if (back[i] >= 0) slot[b + back[i]][e] = rd(c, gp->vary[i].back, e, EU_F);
        }
        if (pt >= 0) slot[b + pt][3] = IF(0.0f);
        for (int i = 0; i < nslot; i += 2) {
            int n = nslot - i >= 2 ? 8 : 4, last = i + 2 >= nslot;
            mo pl = V(newv(c, 1 + n), EU_F);
            c->v[pl.v].nospill = 1; c->v[pl.v].high = (u8)last;
            emit(c, EU_MOV, ty(pl, EU_UD), G(1, EU_UD), NONE);
            for (int e = 0; e < n; e++) { mo a = slot[i + e / 4][e % 4]; int t = a.k == K_IMM ? EU_F : EU_UD; emit(c, EU_MOV, ty(off(pl, 1 + e), t), ty(a, t), NONE); }
            /* SIMD8 write, global offset in 128-bit slots, header (the handles) present */
            send(c, EU_SEND, SFID_URB, NUL(EU_UD), ty(pl, EU_UD), 7u | (u32)i << 4 | 1u << 19 | (u32)(1 + n) << 25)->eot = (u8)last;
        }
    }
    return finish(c, 2, setup, ne * 4, 1, &s->k8);
}

static int compile_fs_width(const glsl_program *gp, const gen9_fs_key *key, gen9_shader *s, int w, int limit)
{
    comp C, *c = &C;
    int nrt = 1;
    for (int i = 0; i < 8; i++) if (key->rt_mask & (1 << i)) nrt = i + 1;
    s->nrt = nrt; s->ubo_bti = nrt; s->tex_base = nrt + 1;
    start(c, gp, s, 1, w, limit);
    c->key = key; c->nfixed = 2;                          /* g0, g1: headers */
    int back[PGL_MAX_VARYING], pt, nvar = gen9_varying_layout(gp, back, &pt);
    if (nvar > 32) refuse(c, "more than 32 varyings");
    s->nattr = nvar; s->flat_mask = 0; s->point_mask = pt >= 0 ? 1u << pt : 0;
    s->linear_bary = s->uses_depth = s->uses_w = 0;
    for (int i = 0; i < gp->nfs_in; i++) {
        int f = gp->fs_in[i].src;
        if (f < PGL_FIN_FRAGCOORD) { if (gp->vary[f].flags & PGL_VARY_NOPERSP) s->linear_bary = 1; }
        else if (f == PGL_FIN_FRAGCOORD) { if (c->used[gp->fs_in[i].reg] & 4) s->uses_depth = 1; if (c->used[gp->fs_in[i].reg] & 8) s->uses_w = 1; }
    }
    /* payload: g2.. perspective barycentrics, linear ones, depth, w; then push constants and the attribute planes */
    int P = c->P, at = 2;
    c->bary = fixedv(c, 2 * P, at, EU_F).v; at += 2 * P;
    if (s->linear_bary) { c->lbary = fixedv(c, 2 * P, at, EU_F).v; at += 2 * P; }
    if (s->uses_depth) { c->depthv = fixedv(c, P, at, EU_F).v; at += P; }
    if (s->uses_w) { c->wv = fixedv(c, P, at, EU_F).v; at += P; }
    int setup[40];
    for (int i = 0; i < 40; i++) setup[i] = -1;
    s->uses_kill = gp->fs.uses_kill || key->alpha_func;
    if (s->uses_kill) scalar_mov(c, FLAG(1), scalar(G(1, EU_UW), 28));                       /* the pixels this thread was started for */
    for (int i = 0; i < gp->nfs_in && !c->bad; i++) {
        int f = gp->fs_in[i].src, r = gp->fs_in[i].reg, u = c->used[r];
        if (!u) continue;
        if (f == PGL_FIN_FRAGCOORD) {
            if (u & 3) {
                mo xy = V(newv(c, P), EU_UW);                /* x of quad 0 (4 words), y of quad 0, x of quad 1 ... */
                c->v[xy.v].nospill = 1;
                for (int h = 0; h < P; h++) {
                    mi *m = emit(c, EU_ADD, off(xy, h), region(G(1, EU_UW), 8 + 8 * h, 1, 2, 0), ty(IU(0x11001010u), EU_IMM_V));
                    m->exec = 16; m->nomask = 1;
                }
                for (int e = 0; e < 2; e++) if (u & (1 << e)) { mo t = T(c, EU_F); un(c, EU_MOV, t, region(xy, e * 8, 4, 2, 1)); bin(c, EU_ADD, wreg(c, r, e, EU_F), t, IF(0.5f)); }
            }
            if (u & 4) un(c, EU_MOV, wreg(c, r, 2, EU_F), V(c->depthv, EU_F));
            if (u & 8) math(c, EU_MATH_INV, wreg(c, r, 3, EU_F), V(c->wv, EU_F), NONE);
        } else if (f == PGL_FIN_FACING) {                    /* g0.0 bit 15: a back face */
            mo t = T(c, EU_D), m = T(c, EU_UD);
            emit(c, EU_ASR, t, scalar(G(0, EU_W), 0), ID(15)); un(c, EU_NOT, m, ty(t, EU_UD));
            bin(c, EU_AND, wreg(c, r, 0, EU_UD), m, IU(0x3F800000u));
        } else if (f == PGL_FIN_ZERO) { for (int e = 0; e < 4; e++) if (u & (1 << e)) un(c, EU_MOV, wreg(c, r, e, EU_F), IF(0.0f)); }
        else {
            int pc = f == PGL_FIN_POINTCOORD, a = pc ? pt : f, flags = pc ? PGL_VARY_NOPERSP * 0 : gp->vary[f].flags, nc = pc ? 2 : gp->vary[f].ncomp;
            int flat = (flags & PGL_VARY_FLAT) || ((flags & PGL_VARY_COLOR) && key->flatshade), two = !pc && key->two_side && back[f] >= 0;
            if (two) { mo t = T(c, EU_D); emit(c, EU_ASR, t, scalar(G(0, EU_W), 0), ID(15)); mo k = t; c->dst[0] = k; }
            for (int side = 0; side <= two; side++) {
                int sl = side ? back[f] : a;
                if (setup[sl] < 0) setup[sl] = fixedv(c, 2, 0, EU_F).v;
                if (flat) s->flat_mask |= 1u << sl;
            }
            for (int e = 0; e < 4; e++) {
                if (!(u & (1 << e))) continue;
                if (e >= nc) { un(c, EU_MOV, wreg(c, r, e, EU_F), IF(e == 3 ? 1.0f : 0.0f)); continue; }
                mo val[2];
                for (int side = 0; side <= two; side++) {
                    mo pl = scalar(off(V(setup[side ? back[f] : a], EU_F), e / 2), (e & 1) * 16);
                    mo d = two ? T(c, EU_F) : wreg(c, r, e, EU_F);
                    if (flat) { pl.sub = (u8)(pl.sub + 12); emit(c, EU_MOV, ty(d, EU_UD), ty(pl, EU_UD), NONE); }
                    else emit(c, EU_PLN, d, pl, V((flags & PGL_VARY_NOPERSP) ? c->lbary : c->bary, EU_F));
                    val[side] = d;
                }
                if (two) { cmp(c, EU_CMOD_NZ, NUL(EU_D), c->dst[0], ID(0), 0); sel(c, wreg(c, r, e, EU_F), val[1], val[0], 1); }
            }
        }
    }
    body(c);
    if (!c->bad && key->alpha_func && gp->color_reg[0] >= 0) {     /* the alpha test, on 8-bit values like the frame buffer */
        static const u8 cm[8] = { 0, EU_CMOD_L, EU_CMOD_Z, EU_CMOD_LE, EU_CMOD_G, EU_CMOD_NZ, EU_CMOD_GE, 0 };
        int f = key->alpha_func & 7;
        if (f == 0) { mo z = scalar(G(0, EU_D), 0); cmp(c, EU_CMOD_NZ, NUL(EU_D), z, z, 1)->pred = 1; }
        else if (f != 7) {
            mo a = T(c, EU_F);
            un(c, EU_MOV, a, rd(c, gp->color_reg[0], 3, EU_F))->sat = 1;
            mo r = tun(c, EU_RNDD, tmad(c, IF(0.5f), a, IF(255.0f)));
            cmp(c, cm[f], NUL(EU_F), r, push(c, GEN9_PUSH_ALPHAREF, 0, 0), 1)->pred = 1;
        }
    }
    s->writes_depth = gp->depth_reg >= 0;
    if (!c->bad) {
        int lastt = 0;
        #define OUTREG(t) (gp->frag_broadcast ? gp->color_reg[0] : gp->color_reg[t])
        for (int t = 0; t < nrt; t++) if ((key->rt_mask & (1 << t)) && OUTREG(t) >= 0) lastt = t;
        for (int t = 0; t <= lastt; t++) {
            int reg = (key->rt_mask & (1 << t)) ? OUTREG(t) : -1, last = t == lastt;
            if (reg < 0 && !last) continue;
            int hdr = s->uses_kill || nrt > 1, n = (hdr ? 2 : 0) + 4 * P + (s->writes_depth ? P : 0), o = 0;
            mo pl = V(newv(c, n), EU_F);
            c->v[pl.v].nospill = 1; c->v[pl.v].high = (u8)last;
            if (hdr) {
                for (int h = 0; h < 2; h++) { mi *m = emit(c, EU_MOV, ty(off(pl, h), EU_UD), G(h, EU_UD), NONE); m->exec = 8; m->nomask = 1; }
                if (nrt > 1) { mo d = ty(pl, EU_UD); d.sub = 8; scalar_mov(c, d, IU((u32)t)); }
                if (s->uses_kill) { mo d = ty(off(pl, 1), EU_UW); d.sub = 28; scalar_mov(c, d, scalar(FLAG(1), 2)); }
                o = 2;
            }
            for (int e = 0; e < 4; e++) emit(c, EU_MOV, ty(off(pl, o + e * P), EU_UD), reg >= 0 ? rd(c, reg, e, EU_UD) : IU(0), NONE);
            if (s->writes_depth) emit(c, EU_MOV, off(pl, o + 4 * P), rd(c, gp->depth_reg, 0, EU_F), NONE)->sat = 1;
            u32 desc = (u32)t | (w == 16 ? 0u : 4u) << 8 | (u32)last << 12 | 12u << 14 | (u32)hdr << 19 | (u32)n << 25;
            mi *m = send(c, EU_SENDC, SFID_RENDER, NUL(EU_UW), ty(pl, EU_UD), desc);
            m->eot = (u8)last;
            if (s->uses_kill) { m->pred = 1; m->flag = 1; }
        }
    }
    return finish(c, at, setup, nvar, 2, w == 16 ? &s->k16 : &s->k8);
}

int gen9_compile_fs(const glsl_program *gp, const gen9_fs_key *key, gen9_shader *s, int limit)
{
    memset(s, 0, sizeof *s);
    gen9_shader wide;
    if (!compile_fs_width(gp, key, s, 8, limit)) return 0;
    /* SIMD16 has the same bindings and push constants, or it is not used: the state is shared */
    memset(&wide, 0, sizeof wide);
    if (compile_fs_width(gp, key, &wide, 16, limit)) {
        if (wide.npush == s->npush && !memcmp(wide.push, s->push, sizeof wide.push[0] * (size_t)s->npush) && wide.ntex == s->ntex && !memcmp(wide.tex, s->tex, sizeof wide.tex) && !s->scratch) s->k16 = wide.k16;
        else free(wide.k16.code);
    }
    return 1;
}
void gen9_shader_free(gen9_shader *s) { free(s->k8.code); free(s->k16.code); s->k8.code = s->k16.code = NULL; }
