/*
 * sm3_ir.c - Direct3D 9 shader byte code to shader IR (sm3_ir.h).
 *
 * The byte code is a register machine very close to the IR (four-component
 * registers, write masks, swizzles, negate / abs source modifiers,
 * saturate), so most instructions map one to one; the rest is expanded
 * into temporaries (lit, dst, the matrix products, crs, nrm, sincos, the
 * ps_1_x source modifiers bias / bx2 / complement / x2 / dz / dw, result
 * shifts). Control flow is structured in the byte code as in the IR;
 * call / callnz are inlined (no recursion in Direct3D), loop / rep become
 * IR loops with a counter. Constants written with def / defi / defb are IR
 * constants, the others are uniform slots (sm3_layout).
 *
 * Not translated (sm3_translate fails with a message): the ps_1_x texture
 * address instructions other than tex / texcoord / texkill / texld / texcrd
 * (texbem, texm3x3*, texreg2*, texdp3*, texdepth, bem), predicates (setp,
 * breakp, predicated instructions), relative addressing of anything but
 * the float constants.
 */
#include "sm3_ir.h"
#include <stdarg.h>

enum { OP_NOP, OP_MOV, OP_ADD, OP_SUB, OP_MAD, OP_MUL, OP_RCP, OP_RSQ, OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_SLT, OP_SGE, OP_EXP, OP_LOG, OP_LIT, OP_DST,
       OP_LRP, OP_FRC, OP_M4x4, OP_M4x3, OP_M3x4, OP_M3x3, OP_M3x2, OP_CALL, OP_CALLNZ, OP_LOOP, OP_RET, OP_ENDLOOP, OP_LABEL, OP_DCL, OP_POW, OP_CRS,
       OP_SGN, OP_ABS, OP_NRM, OP_SINCOS, OP_REP, OP_ENDREP, OP_IF, OP_IFC, OP_ELSE, OP_ENDIF, OP_BREAK, OP_BREAKC, OP_MOVA, OP_DEFB, OP_DEFI,
       OP_TEXCOORD = 64, OP_TEXKILL, OP_TEX, OP_TEXBEM, OP_TEXBEML, OP_TEXREG2AR, OP_TEXREG2GB, OP_TEXM3x2PAD, OP_TEXM3x2TEX, OP_TEXM3x3PAD,
       OP_TEXM3x3TEX, OP_RESERVED0, OP_TEXM3x3SPEC, OP_TEXM3x3VSPEC, OP_EXPP, OP_LOGP, OP_CND, OP_DEF, OP_TEXREG2RGB, OP_TEXDP3TEX,
       OP_TEXM3x2DEPTH, OP_TEXDP3, OP_TEXM3x3, OP_TEXDEPTH, OP_CMP, OP_BEM, OP_DP2ADD, OP_DSX, OP_DSY, OP_TEXLDD, OP_SETP, OP_TEXLDL, OP_BREAKP,
       OP_PHASE = 0xFFFD, OP_COMMENT = 0xFFFE, OP_END = 0xFFFF };
enum { RT_TEMP, RT_INPUT, RT_CONST, RT_ADDR, RT_RASTOUT, RT_ATTROUT, RT_OUTPUT, RT_CONSTINT, RT_COLOROUT, RT_DEPTHOUT, RT_SAMPLER, RT_CONST2, RT_CONST3,
       RT_CONST4, RT_CONSTBOOL, RT_LOOP, RT_TEMPFLOAT16, RT_MISC, RT_LABEL, RT_PREDICATE };
#define RT_TEXTURE RT_ADDR

typedef struct { int reg; u8 swz, neg, abs; } S;
typedef struct { int reg; u8 wm, sat; int shift; } D;
typedef struct { int kind, inst, else_inst, cnt, al, ireg, saved_al; } ctl;

typedef struct T {
    irb b;
    const u32 *tok; int ntok;
    const sm3_layout *lay; const sm3_options *opt; sm3_shader *sh;
    int is_ps, major, minor;
    char *err; int errlen, failed;
    int r_temp[64], r_in[16], r_tex[16], r_addr, r_rast[3], r_attr[2], r_out[16], r_color[4], r_depth, r_misc[2];
    int defc[512], defi[16], defb[16];
    struct { u8 usage, index, declared; } dcl_in[16], dcl_out[16];
    int label_pos[64];
    ctl cs[32]; int ncs;
    int al;                              /* the current loop register */
    int call_depth;
    int fragcoord;                       /* raw gl_FragCoord register, -1 */
} T;

static void fail(T *t, const char *fmt, ...)
{
    if (t->failed) return;
    t->failed = 1;
    if (t->err && t->errlen > 0) { va_list ap; va_start(ap, fmt); extern int pgl_vsnprintf(char *, size_t, const char *, va_list); pgl_vsnprintf(t->err, (size_t)t->errlen, fmt, ap); va_end(ap); }
}

int sm3_vary_slot(int usage, int index)
{
    switch (usage) {
    case SM3_U_COLOR: return index < 2 ? SM3_V_COLOR0 + index : -1;
    case SM3_U_TEXCOORD: return index < 10 ? SM3_V_TEX0 + index : -1;
    case SM3_U_FOG: return SM3_V_FOG;
    case SM3_U_NORMAL: return index < 2 ? SM3_V_NORMAL0 + index : -1;
    case SM3_U_TANGENT: return index == 0 ? SM3_V_TANGENT : -1;
    case SM3_U_BINORMAL: return index == 0 ? SM3_V_BINORMAL : -1;
    case SM3_U_POSITION: return index == 1 ? SM3_V_POSITION1 : -1;
    case SM3_U_BLENDWEIGHT: return index == 0 ? SM3_V_BLENDWEIGHT : -1;
    case SM3_U_BLENDINDICES: return index == 0 ? SM3_V_BLENDINDICES : -1;
    case SM3_U_DEPTH: return index == 0 ? SM3_V_DEPTH : -1;
    }
    return -1;
}

static int rtype(u32 p) { return (int)(((p >> 28) & 7) | ((p >> 8) & 0x18)); }
static int rnum(u32 p) { return (int)(p & 0x7FF); }

/* tokens of an instruction after the opcode token */
static int inst_len(const T *t, u32 tk)
{
    int op = (int)(tk & 0xFFFF);
    if (op == OP_COMMENT) return (int)((tk >> 16) & 0x7FFF);
    if (t->major >= 2) return (int)((tk >> 24) & 0xF);
    switch (op) {
    case OP_NOP: case OP_PHASE: case OP_RET: case OP_ENDLOOP: case OP_ENDREP: case OP_ELSE: case OP_ENDIF: case OP_BREAK: return 0;
    case OP_DEF: case OP_DEFI: return 5;
    case OP_DEFB: return 2;
    case OP_DCL: return 2;
    case OP_TEXCOORD: case OP_TEX: return (t->is_ps && t->major == 1 && t->minor == 4) ? 2 : 1;
    case OP_TEXKILL: case OP_TEXDEPTH: return 1;
    case OP_MOV: case OP_RCP: case OP_RSQ: case OP_EXP: case OP_LOG: case OP_LIT: case OP_FRC: case OP_ABS: case OP_SGN: case OP_NRM: case OP_MOVA:
    case OP_EXPP: case OP_LOGP: case OP_TEXBEM: case OP_TEXBEML: case OP_TEXREG2AR: case OP_TEXREG2GB: case OP_TEXM3x2PAD: case OP_TEXM3x2TEX:
    case OP_TEXM3x3PAD: case OP_TEXM3x3TEX: case OP_TEXM3x3VSPEC: case OP_TEXREG2RGB: case OP_TEXDP3TEX: case OP_TEXM3x2DEPTH: case OP_TEXDP3:
    case OP_TEXM3x3: return 2;
    case OP_MAD: case OP_LRP: case OP_CND: case OP_CMP: case OP_DP2ADD: return 4;
    case OP_TEXM3x3SPEC: case OP_BEM: return 3;
    default: return 3;
    }
}

int sm3_length(const u32 *tok, int max)
{
    if (!tok) return 0;
    T t;
    memset(&t, 0, sizeof t);
    u32 v = tok[0];
    if ((v >> 16) != 0xFFFE && (v >> 16) != 0xFFFF) return 0;
    t.is_ps = (v >> 16) == 0xFFFF; t.major = (v >> 8) & 255; t.minor = v & 255;
    int pos = 1;
    for (;;) {
        if (max && pos >= max) return 0;
        if (pos > 1 << 20) return 0;
        u32 tk = tok[pos];
        if ((tk & 0xFFFF) == OP_END) return pos + 1;
        pos += 1 + inst_len(&t, tk);
    }
}

/* ---- registers ---- */
static int temp_new(T *t) { return irb_reg(&t->b, 1); }
static int get(T *t, int *slot) { if (*slot < 0) *slot = irb_reg(&t->b, 1); return *slot; }
static void ps_input(T *t, int reg, int src)
{
    sm3_shader *sh = t->sh;
    for (int i = 0; i < sh->nps_in; i++) if (sh->ps_in[i].reg == reg) return;
    if (sh->nps_in >= (int)PGL_COUNT(sh->ps_in)) { fail(t, "too many pixel shader inputs"); return; }
    sh->ps_in[sh->nps_in].reg = (u16)reg; sh->ps_in[sh->nps_in].src = (s16)src; sh->nps_in++;
}
static int const_reg(T *t, int type, int num)
{
    const sm3_layout *l = t->lay;
    if (type == RT_CONSTINT) { if (num > 15) { fail(t, "i%d", num); return 0; } return t->defi[num] >= 0 ? t->defi[num] : irb_uniform(&t->b, (t->is_ps ? l->ps_i : l->vs_i) + num); }
    if (type == RT_CONSTBOOL) { if (num > 15) { fail(t, "b%d", num); return 0; } return t->defb[num] >= 0 ? t->defb[num] : irb_uniform(&t->b, (t->is_ps ? l->ps_b : l->vs_b) + num); }
    if (type == RT_CONST2) num += 2048; else if (type == RT_CONST3) num += 4096; else if (type == RT_CONST4) num += 6144;
    int max = t->is_ps ? 224 : 256;
    if (num >= max) { fail(t, "constant register c%d out of range", num); return 0; }
    if (t->defc[num] >= 0) return t->defc[num];
    if (num + 1 > t->sh->max_const) t->sh->max_const = num + 1;
    return irb_uniform(&t->b, (t->is_ps ? l->ps_c : l->vs_c) + num);
}
static int src_reg(T *t, int type, int num)
{
    switch (type) {
    case RT_TEMP: if (num > 63) break; return get(t, &t->r_temp[num]);
    case RT_INPUT:
        if (num > 15) break;
        if (!t->is_ps) {
            if (t->r_in[num] < 0) {
                t->r_in[num] = num;                          /* registers 0-15 are reserved for the attributes */
                sm3_shader *sh = t->sh;
                sh->in[sh->nin].reg = (u16)num; sh->in[sh->nin].usage = t->dcl_in[num].usage; sh->in[sh->nin].index = t->dcl_in[num].index; sh->nin++;
            }
            return num;
        }
        if (t->r_in[num] < 0) {
            int slot = t->major >= 3 ? sm3_vary_slot(t->dcl_in[num].usage, t->dcl_in[num].index) : (num < 2 ? SM3_V_COLOR0 + num : -1);
            if (t->major >= 3 && !t->dcl_in[num].declared) slot = -1;
            if (slot < 0) { fail(t, "pixel shader input v%d has a semantic without a varying slot", num); return 0; }
            ps_input(t, get(t, &t->r_in[num]), slot);
        }
        return t->r_in[num];
    case RT_CONST: case RT_CONST2: case RT_CONST3: case RT_CONST4: case RT_CONSTINT: case RT_CONSTBOOL: return const_reg(t, type, num);
    case RT_ADDR:                                            /* a0 / t# */
        if (!t->is_ps) return get(t, &t->r_addr);
        if (num > 15) break;
        if (t->r_tex[num] < 0) { if (num > 9) break; ps_input(t, get(t, &t->r_tex[num]), SM3_V_TEX0 + num); }
        return t->r_tex[num];
    case RT_LOOP: if (t->al < 0) { fail(t, "aL outside a loop"); return 0; } return t->al;
    case RT_MISC:
        if (num > 1 || !t->is_ps) break;
        if (t->r_misc[num] < 0) {
            int raw = irb_reg(&t->b, 1), r = get(t, &t->r_misc[num]);
            ps_input(t, raw, num == 0 ? PGL_FIN_FRAGCOORD : PGL_FIN_FACING);
            /* prologue values are written where the register is first used: both are pure functions of the input */
            if (num == 0) irb_op(&t->b, IR_ADD, r, 15, raw, SWZ_XYZW, irb_const(&t->b, -0.5f, -0.5f, 0, 0), SWZ_XYZW, -1, 0);        /* vPos: pixel coordinates */
            else irb_op(&t->b, IR_MAD, r, 15, raw, SWZ_XXXX, irb_const(&t->b, 2, 2, 2, 2), SWZ_XYZW, irb_const(&t->b, -1, -1, -1, -1), SWZ_XYZW);   /* vFace: +1 front, -1 back */
        }
        return t->r_misc[num];
    case RT_COLOROUT: if (num < 4 && t->is_ps) return get(t, &t->r_color[num]); break;      /* readable in practice (mov oC0 then reuse is not valid, but harmless) */
    }
    fail(t, "source register type %d number %d is not supported", type, num);
    return 0;
}
static int dst_reg(T *t, int type, int num)
{
    switch (type) {
    case RT_TEMP: if (num > 63) break; return get(t, &t->r_temp[num]);
    case RT_ADDR:
        if (!t->is_ps) return get(t, &t->r_addr);
        if (num > 15) break;
        if (t->r_tex[num] < 0) { if (num <= 9) ps_input(t, get(t, &t->r_tex[num]), SM3_V_TEX0 + num); else get(t, &t->r_tex[num]); }
        return t->r_tex[num];
    case RT_RASTOUT: if (num > 2 || t->is_ps) break; return get(t, &t->r_rast[num]);
    case RT_ATTROUT: if (num > 1 || t->is_ps) break; return get(t, &t->r_attr[num]);
    case RT_OUTPUT: if (num > 15 || t->is_ps) break; return get(t, &t->r_out[num]);
    case RT_COLOROUT: if (num > 3 || !t->is_ps) break; return get(t, &t->r_color[num]);
    case RT_DEPTHOUT: if (!t->is_ps) break; t->b.writes_depth = 1; return get(t, &t->r_depth);
    }
    fail(t, "destination register type %d number %d is not supported", type, num);
    return irb_reg(&t->b, 1);
}

static u8 swz_compose(u8 reg_swz, u8 pick) { u8 s = 0; for (int i = 0; i < 4; i++) s |= (u8)(SWZ(reg_swz, SWZ(pick, i)) << (i * 2)); return s; }
static S s_reg(int reg) { S s = { reg, SWZ_XYZW, 0, 0 }; return s; }
static S s_pick(S a, u8 pick) { a.swz = swz_compose(a.swz, pick); return a; }
static S s_neg(S a) { a.neg = !a.neg; return a; }
static S s_abs(S a) { a.abs = 1; a.neg = 0; return a; }
static S k4(T *t, float x, float y, float z, float w) { return s_reg(irb_const(&t->b, x, y, z, w)); }
static S k1(T *t, float x) { return k4(t, x, x, x, x); }

/* a raw IR instruction: dst.wm = op(a, b, c) */
static ir_inst *raw(T *t, int op, int dst, int wm, const S *a, const S *b, const S *c)
{
    ir_inst *q = irb_emit(&t->b, op);
    q->dst = (u16)dst; q->wmask = (u8)wm;
    const S *s[3] = { a, b, c };
    for (int i = 0; i < 3; i++) if (s[i]) {
        q->src[i] = (u16)s[i]->reg; q->swz[i] = s[i]->swz;
        if (s[i]->neg) q->mod |= MOD_NEG(i);
        if (s[i]->abs) q->mod |= MOD_ABS(i);
    }
    return q;
}
static S tmp_op(T *t, int op, int wm, const S *a, const S *b, const S *c) { int r = temp_new(t); raw(t, op, r, wm, a, b, c); return s_reg(r); }
/* the instruction's destination: saturate and the ps_1_x result shift */
static void out(T *t, int op, const D *d, const S *a, const S *b, const S *c)
{
    if (!d->shift) { ir_inst *q = raw(t, op, d->reg, d->wm, a, b, c); if (d->sat) q->mod |= MOD_SAT; return; }
    S r = tmp_op(t, op, d->wm, a, b, c);
    float f = d->shift < 8 ? (float)(1 << d->shift) : 1.0f / (float)(1 << (16 - d->shift));
    S k = k1(t, f);
    ir_inst *q = raw(t, IR_MUL, d->reg, d->wm, &r, &k, NULL);
    if (d->sat) q->mod |= MOD_SAT;
}

/* ---- parameters ---- */
static S rd_src(T *t, int *pos)
{
    u32 p = t->tok[(*pos)++];
    int type = rtype(p), num = rnum(p), mod = (int)((p >> 24) & 15);
    S s;
    if (p & 0x2000) {                                         /* relative: c[a0.x + n] / c[aL + n] */
        S rel;
        if (t->major >= 2) { u32 rp = t->tok[(*pos)++]; rel = s_reg(src_reg(t, rtype(rp), rnum(rp))); rel.swz = swz_compose((u8)((rp >> 16) & 255), SWZ_XXXX); }
        else { rel = s_reg(src_reg(t, RT_ADDR, 0)); rel.swz = SWZ_XXXX; }
        if (type != RT_CONST) { fail(t, "relative addressing of register type %d is not supported", type); return s_reg(0); }
        S off = k1(t, (float)num);
        S idx = tmp_op(t, IR_ADD, 1, &rel, &off, NULL);
        int r = temp_new(t), max = t->is_ps ? 224 : 256;
        ir_inst *q = raw(t, IR_LDU, r, 15, &idx, NULL, NULL);
        q->imm = t->is_ps ? t->lay->ps_c : t->lay->vs_c; q->imm2 = max; q->imm3 = 1;
        t->sh->max_const = max;
        s = s_reg(r);
    } else s = s_reg(src_reg(t, type, num));
    s.swz = (u8)((p >> 16) & 255);
    switch (mod) {
    case 0: break;
    case 1: s.neg = 1; break;
    case 2: case 3: { S k = k1(t, -0.5f); s = tmp_op(t, IR_ADD, 15, &s, &k, NULL); s.neg = mod == 3; break; }                    /* bias */
    case 4: case 5: { S k = k1(t, 2), m = k1(t, -1); s = tmp_op(t, IR_MAD, 15, &s, &k, &m); s.neg = mod == 5; break; }           /* bx2 */
    case 6: { S one = k1(t, 1), n = s_neg(s); s = tmp_op(t, IR_ADD, 15, &one, &n, NULL); break; }                                /* 1 - x */
    case 7: case 8: { S k = k1(t, 2); s = tmp_op(t, IR_MUL, 15, &s, &k, NULL); s.neg = mod == 8; break; }
    case 9: case 10: { S base = s_reg(s.reg), dv = s_pick(base, mod == 9 ? 0xAA : 0xFF); s = tmp_op(t, IR_DIV, 15, &s, &dv, NULL); break; }   /* / z, / w */
    case 11: s.abs = 1; break;
    case 12: s.abs = 1; s.neg = 1; break;
    case 13: s = tmp_op(t, IR_NOT, 15, &s, NULL, NULL); break;
    default: fail(t, "source modifier %d", mod);
    }
    return s;
}
static D rd_dst(T *t, int *pos, int *type_out, int *num_out)
{
    u32 p = t->tok[(*pos)++];
    D d;
    int type = rtype(p), num = rnum(p);
    if (p & 0x2000) fail(t, "relative addressing of a destination");
    d.reg = dst_reg(t, type, num);
    d.wm = (u8)((p >> 16) & 15);
    d.sat = (u8)((p >> 20) & 1);
    d.shift = (int)((p >> 24) & 15);
    if (type_out) *type_out = type;
    if (num_out) *num_out = num;
    return d;
}

/* ---- control flow ---- */
static ctl *push(T *t, int kind, int inst)
{
    if (t->ncs >= 32) { fail(t, "control flow nested too deeply"); t->ncs = 31; }
    ctl *c = &t->cs[t->ncs++];
    memset(c, 0, sizeof *c);
    c->kind = kind; c->inst = inst; c->else_inst = -1;
    return c;
}
static void emit_if(T *t, const S *cond)
{
    int i = t->b.n;
    raw(t, IR_IF, 0, 0, cond, NULL, NULL);
    push(t, IR_IF, i);
}
static int cmp_op(int code, int invert)
{
    static const int ops[7] = { 0, IR_SGT, IR_SEQ, IR_SGE, IR_SLT, IR_SNE, IR_SLE }, inv[7] = { 0, IR_SLE, IR_SNE, IR_SLT, IR_SGE, IR_SEQ, IR_SGT };
    if (code < 1 || code > 6) return IR_SNE;
    return invert ? inv[code] : ops[code];
}
static void begin_loop(T *t, const S *ireg, int with_al)
{
    S zero = k1(t, 0);
    int cnt = temp_new(t), al = -1;
    raw(t, IR_MOV, cnt, 1, &zero, NULL, NULL);
    if (with_al) { al = temp_new(t); S st = s_pick(*ireg, 0x55); raw(t, IR_MOV, al, 1, &st, NULL, NULL); }      /* aL = i.y */
    int i = t->b.n;
    irb_emit(&t->b, IR_LOOP);
    ctl *c = push(t, IR_LOOP, i);
    c->cnt = cnt; c->al = al; c->ireg = ireg->reg; c->saved_al = t->al;
    if (with_al) t->al = al;
    S sc = s_reg(cnt), n = s_pick(*ireg, SWZ_XXXX);
    S go = tmp_op(t, IR_SLT, 1, &sc, &n, NULL);
    raw(t, IR_BRKIF, 0, 0, &go, NULL, NULL);
}
static void end_loop(T *t)
{
    if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_LOOP) { fail(t, "endloop / endrep without a loop"); return; }
    ctl *c = &t->cs[--t->ncs];
    int join = t->b.n;
    irb_emit(&t->b, IR_CONTJOIN);
    S sc = s_reg(c->cnt), one = k1(t, 1);
    raw(t, IR_ADD, c->cnt, 1, &sc, &one, NULL);
    if (c->al >= 0) { S a = s_reg(c->al), st = s_reg(c->ireg); st.swz = 0xAA; raw(t, IR_ADD, c->al, 1, &a, &st, NULL); }   /* aL += i.z */
    int end = t->b.n;
    ir_inst *q = irb_emit(&t->b, IR_ENDLOOP);
    q->imm = c->inst;
    t->b.code[c->inst].imm = end; t->b.code[c->inst].imm2 = join;
    t->al = c->saved_al;
}

static int sampler_slot(T *t, int n)
{
    if (n > 15) { fail(t, "sampler %d", n); n = 0; }
    t->sh->samp_used |= 1u << n;
    return (t->is_ps ? t->lay->ps_samp : t->lay->vs_samp) + n;
}
/* dst = sample(sampler n, coords); kind: IR_TEX / IR_TXB (bias in w) / IR_TXL (lod in w); proj: divide by w first */
static void tex_op(T *t, const D *d, S co, int n, int kind, int proj, const S *ddx, const S *ddy, u8 result_swz)
{
    if (proj) { S w = s_pick(co, 0xFF); co = tmp_op(t, IR_DIV, 15, &co, &w, NULL); }
    S a1 = s_pick(co, 0xFF);
    int r = temp_new(t);
    ir_inst *q = raw(t, kind, r, 15, &co, kind == IR_TXD ? ddx : &a1, kind == IR_TXD ? ddy : NULL);
    q->imm = sampler_slot(t, n); q->imm2 = t->sh->samp_target[n];
    S res = s_reg(r);
    res.swz = result_swz;
    out(t, IR_MOV, d, &res, NULL, NULL);
}

static void translate(T *t, int pos);

static void inline_call(T *t, int label)
{
    if (label < 0 || label > 63 || t->label_pos[label] < 0) { fail(t, "call to an undefined label"); return; }
    if (t->call_depth >= 8) { fail(t, "calls nested too deeply"); return; }
    t->call_depth++;
    int ncs = t->ncs;
    translate(t, t->label_pos[label]);
    if (t->ncs != ncs) fail(t, "unbalanced control flow in a subroutine");
    t->call_depth--;
}

static void translate(T *t, int pos)
{
    while (!t->failed) {
        if (t->ntok && pos >= t->ntok) { fail(t, "the byte code has no end token"); return; }
        u32 tk = t->tok[pos];
        int op = (int)(tk & 0xFFFF), len = inst_len(t, tk), p = pos + 1, ctrl = (int)((tk >> 16) & 0xFF);
        pos += 1 + len;
        if (op == OP_END) return;
        if (tk & 0x10000000) { fail(t, "predicated instructions are not supported"); return; }
        D d; S a, b, c;
        int dtype = 0, dnum = 0;
        switch (op) {
        case OP_NOP: case OP_COMMENT: case OP_PHASE: case OP_DCL: case OP_DEF: case OP_DEFI: case OP_DEFB: break;
        case OP_LABEL: if (t->call_depth == 0) return; break;       /* main ran into the subroutines: the end */
        case OP_RET: return;
        case OP_MOV: case OP_MOVA:
            d = rd_dst(t, &p, &dtype, &dnum); a = rd_src(t, &p);
            if (!t->is_ps && dtype == RT_ADDR) out(t, op == OP_MOVA || t->major >= 2 ? IR_ROUND : IR_FLOOR, &d, &a, NULL, NULL);
            else out(t, IR_MOV, &d, &a, NULL, NULL);
            break;
        case OP_ADD: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_ADD, &d, &a, &b, NULL); break;
        case OP_SUB: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = s_neg(rd_src(t, &p)); out(t, IR_ADD, &d, &a, &b, NULL); break;
        case OP_MAD: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); c = rd_src(t, &p); out(t, IR_MAD, &d, &a, &b, &c); break;
        case OP_MUL: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_MUL, &d, &a, &b, NULL); break;
        case OP_RCP: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_RCP, &d, &a, NULL, NULL); break;
        case OP_RSQ: d = rd_dst(t, &p, 0, 0); a = s_abs(rd_src(t, &p)); out(t, IR_RSQ, &d, &a, NULL, NULL); break;
        case OP_DP3: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_DP3, &d, &a, &b, NULL); break;
        case OP_DP4: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_DP4, &d, &a, &b, NULL); break;
        case OP_MIN: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_MIN, &d, &a, &b, NULL); break;
        case OP_MAX: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_MAX, &d, &a, &b, NULL); break;
        case OP_SLT: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_SLT, &d, &a, &b, NULL); break;
        case OP_SGE: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); out(t, IR_SGE, &d, &a, &b, NULL); break;
        case OP_EXP: case OP_EXPP: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_EXP2, &d, &a, NULL, NULL); break;
        case OP_LOG: case OP_LOGP: d = rd_dst(t, &p, 0, 0); a = s_abs(rd_src(t, &p)); out(t, IR_LOG2, &d, &a, NULL, NULL); break;
        case OP_FRC: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_FRACT, &d, &a, NULL, NULL); break;
        case OP_ABS: d = rd_dst(t, &p, 0, 0); a = s_abs(rd_src(t, &p)); out(t, IR_MOV, &d, &a, NULL, NULL); break;
        case OP_SGN: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_SIGN, &d, &a, NULL, NULL); break;
        case OP_LRP: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); c = rd_src(t, &p); out(t, IR_LRP, &d, &a, &b, &c); break;
        case OP_POW: d = rd_dst(t, &p, 0, 0); a = s_abs(rd_src(t, &p)); b = rd_src(t, &p); out(t, IR_POW, &d, &a, &b, NULL); break;
        case OP_DSX: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_DDX, &d, &a, NULL, NULL); break;
        case OP_DSY: d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_DDY, &d, &a, NULL, NULL); break;
        case OP_CMP: {                                              /* s0 >= 0 ? s1 : s2 */
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); c = rd_src(t, &p);
            S z = k1(t, 0), m = tmp_op(t, IR_SGE, 15, &a, &z, NULL);
            out(t, IR_SEL, &d, &m, &b, &c);
            break;
        }
        case OP_CND: {                                              /* s0 > 0.5 ? s1 : s2 */
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); c = rd_src(t, &p);
            S h = k1(t, 0.5f), m = tmp_op(t, IR_SGT, 15, &a, &h, NULL);
            out(t, IR_SEL, &d, &m, &b, &c);
            break;
        }
        case OP_DP2ADD: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p); c = rd_src(t, &p);
            S dp = tmp_op(t, IR_DP2, 15, &a, &b, NULL);
            out(t, IR_ADD, &d, &dp, &c, NULL);
            break;
        }
        case OP_LIT: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
            S z = k1(t, 0), lo = k1(t, -127.9961f), hi = k1(t, 127.9961f);
            int r = temp_new(t), cnd = temp_new(t);
            S sx = s_pick(a, SWZ_XXXX), sy = s_pick(a, 0x55), sw = s_pick(a, 0xFF);
            raw(t, IR_MAX, r, 1, &sx, &z, NULL);                                    /* r.x = max(n.l, 0) */
            raw(t, IR_MAX, r, 2, &sy, &z, NULL);                                    /* r.y = max(n.h, 0) */
            raw(t, IR_CLAMP, r, 4, &sw, &lo, &hi);                                  /* r.z = power */
            S ry = s_reg(r), rz = s_reg(r); ry.swz = 0x55; rz.swz = 0xAA;
            raw(t, IR_POW, r, 8, &ry, &rz, NULL);                                   /* r.w = pow */
            raw(t, IR_SGT, cnd, 3, &a, &z, NULL);                                   /* (n.l > 0, n.h > 0) with the source swizzle */
            S cx = s_reg(cnd), cy = s_reg(cnd), rw = s_reg(r); cx.swz = SWZ_XXXX; cy.swz = 0x55; rw.swz = 0xFF;
            raw(t, IR_AND, cnd, 1, &cx, &cy, NULL);
            raw(t, IR_SEL, r, 4, &cx, &rw, &z);                                     /* r.z = specular */
            S one = k1(t, 1);
            { S rx = s_reg(r); rx.swz = SWZ_XXXX; raw(t, IR_MOV, r, 2, &rx, NULL, NULL); }      /* r.y = diffuse */
            raw(t, IR_MOV, r, 9, &one, NULL, NULL);                                 /* r.x = r.w = 1 */
            S res = s_reg(r);
            out(t, IR_MOV, &d, &res, NULL, NULL);
            break;
        }
        case OP_DST: {                                              /* (1, s0.y * s1.y, s0.z, s1.w) */
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p);
            int r = temp_new(t);
            S one = k1(t, 1);
            raw(t, IR_MOV, r, 1, &one, NULL, NULL);
            raw(t, IR_MUL, r, 2, &a, &b, NULL);
            raw(t, IR_MOV, r, 4, &a, NULL, NULL);
            raw(t, IR_MOV, r, 8, &b, NULL, NULL);
            S res = s_reg(r);
            out(t, IR_MOV, &d, &res, NULL, NULL);
            break;
        }
        case OP_M4x4: case OP_M4x3: case OP_M3x4: case OP_M3x3: case OP_M3x2: {
            int rows = op == OP_M4x4 || op == OP_M3x4 ? 4 : op == OP_M3x2 ? 2 : 3, dp = op == OP_M4x4 || op == OP_M4x3 ? IR_DP4 : IR_DP3;
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
            u32 mp = t->tok[p];
            int mtype = rtype(mp), mnum = rnum(mp);
            if ((mp & 0x2000) || !(mtype == RT_CONST || mtype == RT_CONST2 || mtype == RT_CONST3 || mtype == RT_CONST4 || mtype == RT_TEMP || mtype == RT_INPUT)) { fail(t, "matrix operand"); break; }
            int r = temp_new(t);
            for (int i = 0; i < rows; i++) { S row = s_reg(src_reg(t, mtype, mnum + i)); raw(t, dp, r, 1 << i, &a, &row, NULL); }
            S res = s_reg(r);
            D dd = d; dd.wm &= (u8)((1 << rows) - 1);
            out(t, IR_MOV, &dd, &res, NULL, NULL);
            break;
        }
        case OP_CRS: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); b = rd_src(t, &p);
            S a1 = s_pick(a, 0xC9), b1 = s_pick(b, 0xD2), a2 = s_neg(s_pick(a, 0xD2)), b2 = s_pick(b, 0xC9);        /* yzx, zxy */
            S m = tmp_op(t, IR_MUL, 7, &a1, &b1, NULL);
            S r = tmp_op(t, IR_MAD, 7, &a2, &b2, &m);
            D dd = d; dd.wm &= 7;
            out(t, IR_MOV, &dd, &r, NULL, NULL);
            break;
        }
        case OP_NRM: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
            S l = tmp_op(t, IR_DP3, 1, &a, &a, NULL);
            S q = tmp_op(t, IR_RSQ, 1, &l, NULL, NULL);
            q.swz = SWZ_XXXX;
            out(t, IR_MUL, &d, &a, &q, NULL);
            break;
        }
        case OP_SINCOS: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
            int r = temp_new(t);
            S ax = s_pick(a, SWZ_XXXX);
            raw(t, IR_COS, r, 1, &ax, NULL, NULL);
            raw(t, IR_SIN, r, 2, &ax, NULL, NULL);
            S res = s_reg(r);
            D dd = d; dd.wm &= 3;
            out(t, IR_MOV, &dd, &res, NULL, NULL);
            break;
        }
        /* ---- control flow ---- */
        case OP_IF: a = rd_src(t, &p); a = s_pick(a, SWZ_XXXX); if (a.neg || a.abs) a = tmp_op(t, IR_MOV, 1, &a, NULL, NULL); emit_if(t, &a); break;
        case OP_IFC: { a = rd_src(t, &p); b = rd_src(t, &p); S m = tmp_op(t, cmp_op(ctrl & 7, 0), 1, &a, &b, NULL); emit_if(t, &m); break; }
        case OP_ELSE: {
            if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_IF) { fail(t, "else without if"); break; }
            ctl *cf = &t->cs[t->ncs - 1];
            cf->else_inst = t->b.n;
            irb_emit(&t->b, IR_ELSE);
            break;
        }
        case OP_ENDIF: {
            if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_IF) { fail(t, "endif without if"); break; }
            ctl *cf = &t->cs[--t->ncs];
            int end = t->b.n;
            irb_emit(&t->b, IR_ENDIF);
            t->b.code[cf->inst].imm = cf->else_inst >= 0 ? cf->else_inst : end; t->b.code[cf->inst].imm2 = end;
            if (cf->else_inst >= 0) t->b.code[cf->else_inst].imm = end;
            break;
        }
        case OP_REP: a = rd_src(t, &p); a.swz = SWZ_XYZW; begin_loop(t, &a, 0); break;
        case OP_LOOP: p++; a = rd_src(t, &p); a.swz = SWZ_XYZW; begin_loop(t, &a, 1); break;      /* loop aL, i# */
        case OP_ENDREP: case OP_ENDLOOP: end_loop(t); break;
        case OP_BREAK: irb_emit(&t->b, IR_BRK); break;
        case OP_BREAKC: { a = rd_src(t, &p); b = rd_src(t, &p); S m = tmp_op(t, cmp_op(ctrl & 7, 1), 1, &a, &b, NULL); raw(t, IR_BRKIF, 0, 0, &m, NULL, NULL); break; }
        case OP_CALL: inline_call(t, rnum(t->tok[p])); break;
        case OP_CALLNZ: {
            int label = rnum(t->tok[p]); p++;
            a = rd_src(t, &p); a = s_pick(a, SWZ_XXXX);
            if (a.neg || a.abs) a = tmp_op(t, IR_MOV, 1, &a, NULL, NULL);
            emit_if(t, &a);
            inline_call(t, label);
            ctl *cf = &t->cs[--t->ncs];
            int end = t->b.n;
            irb_emit(&t->b, IR_ENDIF);
            t->b.code[cf->inst].imm = t->b.code[cf->inst].imm2 = end;
            break;
        }
        /* ---- texturing ---- */
        case OP_TEXKILL: {
            u32 dp = t->tok[p];
            int reg = src_reg(t, rtype(dp), rnum(dp)), wm = t->major >= 2 ? (int)((dp >> 16) & 15) : 7;
            if (!wm) break;
            int first = 0;
            while (!(wm & (1 << first))) first++;
            u8 sw = 0;
            for (int i = 0; i < 4; i++) sw |= (u8)(((wm & (1 << i)) ? i : first) << (i * 2));
            S s = s_reg(reg), z = k1(t, 0);
            s.swz = sw;
            S neg = tmp_op(t, IR_SLT, 15, &s, &z, NULL);
            S any = tmp_op(t, IR_ANY4, 1, &neg, NULL, NULL);
            raw(t, IR_KILLIF, 0, 0, &any, NULL, NULL);
            break;
        }
        case OP_TEXCOORD:
            if (t->major == 1 && t->minor == 4) { d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); out(t, IR_MOV, &d, &a, NULL, NULL); break; }      /* texcrd */
            d = rd_dst(t, &p, 0, 0);                              /* texcoord t#: the clamped coordinate */
            { S s = s_reg(d.reg), one = k1(t, 1); raw(t, IR_MOV, d.reg, 7, &s, NULL, NULL)->mod |= MOD_SAT; raw(t, IR_MOV, d.reg, 8, &one, NULL, NULL); }
            break;
        case OP_TEX:
            if (t->major >= 2) {                                  /* texld dst, coords, s# (texldp / texldb by the opcode's flags) */
                d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
                u32 sp = t->tok[p];
                tex_op(t, &d, a, rnum(sp), (ctrl & 2) ? IR_TXB : IR_TEX, ctrl & 1, NULL, NULL, (u8)((sp >> 16) & 255));
            } else if (t->minor == 4) {                           /* texld r#, t#: the stage is the destination's number */
                d = rd_dst(t, &p, &dtype, &dnum); a = rd_src(t, &p);
                tex_op(t, &d, a, dnum, IR_TEX, 0, NULL, NULL, SWZ_XYZW);
            } else {                                              /* tex t#: sample stage # at its own coordinate */
                d = rd_dst(t, &p, &dtype, &dnum);
                tex_op(t, &d, s_reg(d.reg), dnum, IR_TEX, 0, NULL, NULL, SWZ_XYZW);
            }
            break;
        case OP_TEXLDL: { d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p); u32 sp = t->tok[p]; tex_op(t, &d, a, rnum(sp), IR_TXL, 0, NULL, NULL, (u8)((sp >> 16) & 255)); break; }
        case OP_TEXLDD: {
            d = rd_dst(t, &p, 0, 0); a = rd_src(t, &p);
            u32 sp = t->tok[p++];
            b = rd_src(t, &p); c = rd_src(t, &p);
            if (b.neg || b.abs) b = tmp_op(t, IR_MOV, 15, &b, NULL, NULL);
            tex_op(t, &d, a, rnum(sp), IR_TXD, 0, &b, &c, (u8)((sp >> 16) & 255));
            break;
        }
        default: fail(t, "instruction %d is not supported", op); break;
        }
    }
}

/* declarations, constants and labels, before any code */
static void prescan(T *t)
{
    int pos = 1;
    for (;;) {
        if (t->ntok && pos >= t->ntok) { fail(t, "the byte code has no end token"); return; }
        u32 tk = t->tok[pos];
        int op = (int)(tk & 0xFFFF), len = inst_len(t, tk), p = pos + 1;
        if (op == OP_END) return;
        if (op == OP_DCL) {
            u32 u = t->tok[p], r = t->tok[p + 1];
            int type = rtype(r), num = rnum(r);
            if (type == RT_SAMPLER && num < 16) {
                int st = (int)((u >> 27) & 15);
                t->sh->samp_target[num] = st == 3 ? PGL_TEX_CUBE : st == 4 ? PGL_TEX_3D : PGL_TEX_2D;
                if (st == 4) fail(t, "volume textures are not supported");
            } else if (type == RT_INPUT && num < 16) { t->dcl_in[num].usage = (u8)(u & 31); t->dcl_in[num].index = (u8)((u >> 16) & 15); t->dcl_in[num].declared = 1; }
            else if (type == RT_OUTPUT && num < 16) { t->dcl_out[num].usage = (u8)(u & 31); t->dcl_out[num].index = (u8)((u >> 16) & 15); t->dcl_out[num].declared = 1; }
        } else if (op == OP_DEF) {
            int num = rnum(t->tok[p]), type = rtype(t->tok[p]);
            if (type == RT_CONST2) num += 2048;
            float f[4];
            memcpy(f, &t->tok[p + 1], 16);
            if (num < 512) t->defc[num] = irb_const(&t->b, f[0], f[1], f[2], f[3]);
        } else if (op == OP_DEFI) {
            int num = rnum(t->tok[p]);
            const s32 *v = (const s32 *)&t->tok[p + 1];
            if (num < 16) t->defi[num] = irb_const(&t->b, (float)v[0], (float)v[1], (float)v[2], (float)v[3]);
        } else if (op == OP_DEFB) {
            int num = rnum(t->tok[p]);
            float v = t->tok[p + 1] ? 1.0f : 0.0f;
            if (num < 16) t->defb[num] = irb_const(&t->b, v, v, v, v);
        } else if (op == OP_LABEL) {
            int num = rnum(t->tok[p]);
            if (num < 64) t->label_pos[num] = pos + 1 + len;
        }
        pos += 1 + len;
    }
}

int sm3_translate(const u32 *tokens, int ntokens, const sm3_layout *lay, const sm3_options *opt, sm3_shader *sh, char *err, int errlen)
{
    static const sm3_options no_opt;
    T *t = pgl_zalloc(sizeof *t);
    memset(sh, 0, sizeof *sh);
    if (err && errlen) err[0] = 0;
    t->tok = tokens; t->ntok = ntokens; t->lay = lay; t->opt = opt ? opt : &no_opt; t->sh = sh; t->err = err; t->errlen = errlen;
    irb_init(&t->b);
    u32 v = tokens[0];
    if ((v >> 16) != 0xFFFE && (v >> 16) != 0xFFFF) { fail(t, "not Direct3D 9 shader byte code (version token %08x)", v); free(t); return 0; }
    t->is_ps = sh->is_ps = (v >> 16) == 0xFFFF;
    t->major = sh->major = (int)((v >> 8) & 255); t->minor = sh->minor = (int)(v & 255);
    if (t->major < 1 || t->major > 3) fail(t, "shader model %d.%d", t->major, t->minor);
    #define FILL(a) for (size_t i = 0; i < PGL_COUNT(a); i++) (a)[i] = -1
    FILL(t->r_temp); FILL(t->r_in); FILL(t->r_tex); FILL(t->r_rast); FILL(t->r_attr); FILL(t->r_out); FILL(t->r_color); FILL(t->r_misc);
    FILL(t->defc); FILL(t->defi); FILL(t->defb); FILL(t->label_pos); FILL(sh->out);
    #undef FILL
    t->r_addr = t->r_depth = t->al = t->fragcoord = -1;
    sh->pos_reg = sh->psize_reg = sh->depth_reg = -1;
    for (int i = 0; i < 4; i++) sh->color_reg[i] = -1;
    for (int i = 0; i < 16; i++) sh->samp_target[i] = (t->opt->cube_mask & (1u << i)) ? PGL_TEX_CUBE : PGL_TEX_2D;
    if (!t->is_ps) irb_reg(&t->b, 16);                       /* v0 - v15 */
    if (!t->failed) prescan(t);
    if (!t->failed) translate(t, 1);
    if (!t->failed && t->ncs) fail(t, "unterminated if / loop");

    if (!t->failed && !t->is_ps) {
        if (t->major < 3) {
            sh->pos_reg = t->r_rast[0]; sh->psize_reg = t->r_rast[2];
            for (int i = 0; i < 2; i++) if (t->r_attr[i] >= 0) {  /* colours are clamped below 3.0 */
                S s = s_reg(t->r_attr[i]);
                raw(t, IR_MOV, t->r_attr[i], 15, &s, NULL, NULL)->mod |= MOD_SAT;
                sh->out[SM3_V_COLOR0 + i] = (s16)t->r_attr[i];
            }
            for (int i = 0; i < 8; i++) if (t->r_out[i] >= 0) sh->out[SM3_V_TEX0 + i] = (s16)t->r_out[i];
            if (t->r_rast[1] >= 0) sh->out[SM3_V_FOG] = (s16)t->r_rast[1];
        } else {
            for (int i = 0; i < 16; i++) {
                if (t->r_out[i] < 0) continue;
                int u = t->dcl_out[i].usage, ix = t->dcl_out[i].index;
                if (u == SM3_U_POSITION && ix == 0) sh->pos_reg = t->r_out[i];
                else if (u == SM3_U_PSIZE) sh->psize_reg = t->r_out[i];
                else { int slot = sm3_vary_slot(u, ix); if (slot < 0) fail(t, "vertex shader output o%d has a semantic without a varying slot", i); else sh->out[slot] = (s16)t->r_out[i]; }
            }
        }
        if (sh->pos_reg < 0) fail(t, "the vertex shader does not write a position");
    }
    if (!t->failed && t->is_ps) {
        int c0 = t->major == 1 ? t->r_temp[0] : t->r_color[0];
        if (t->major >= 2) for (int i = 1; i < 4; i++) sh->color_reg[i] = t->r_color[i];
        sh->depth_reg = t->r_depth;
        if (c0 < 0) fail(t, "the pixel shader does not write a colour");
        /* fog after the shader (the fixed-function fog stage still applies below ps_3_0) */
        if (!t->failed && t->opt->fog != SM3_FOG_NONE && t->major < 3) {
            S f;
            if (t->opt->fog == SM3_FOG_VERTEX) {
                int fr = irb_reg(&t->b, 1);
                ps_input(t, fr, SM3_V_FOG);
                f = s_reg(fr); f.swz = SWZ_XXXX;
            } else {
                int raw_fc = irb_reg(&t->b, 1);
                ps_input(t, raw_fc, PGL_FIN_FRAGCOORD);
                S z = s_reg(raw_fc), fp = s_reg(irb_uniform(&t->b, t->lay->fog_params));
                z.swz = 0xAA;
                if (t->opt->fog == SM3_FOG_LINEAR) {             /* (end - z) / (end - start) */
                    S e = s_pick(fp, 0x55), inv = s_pick(fp, 0xFF), nz = s_neg(z);
                    S dlt = tmp_op(t, IR_ADD, 1, &e, &nz, NULL);
                    f = tmp_op(t, IR_MUL, 1, &dlt, &inv, NULL);
                } else {
                    S dn = s_pick(fp, 0xAA);
                    S x = tmp_op(t, IR_MUL, 1, &z, &dn, NULL);
                    if (t->opt->fog == SM3_FOG_EXP2) x = tmp_op(t, IR_MUL, 1, &x, &x, NULL);
                    x.neg = 1;
                    f = tmp_op(t, IR_EXP, 1, &x, NULL, NULL);
                }
                f.swz = SWZ_XXXX;
            }
            S z0 = k1(t, 0), o1 = k1(t, 1);
            f = tmp_op(t, IR_CLAMP, 1, &f, &z0, &o1);
            f.swz = SWZ_XXXX;
            S col = s_reg(c0), fc = s_reg(irb_uniform(&t->b, t->lay->fog_color));
            raw(t, IR_LRP, c0, 7, &f, &col, &fc);                /* f * colour + (1 - f) * fog colour */
        }
        sh->color_reg[0] = c0;
    }
    int ok = !t->failed;
    if (ok) irb_finish(&t->b, &sh->ir); else irb_free(&t->b);
    free(t);
    return ok;
}

void sm3_free(sm3_shader *s) { ir_free(&s->ir); }
