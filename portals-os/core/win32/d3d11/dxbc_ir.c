/*
 * dxbc_ir.c - Direct3D 10 / 11 shader byte code to shader IR (dxbc_ir.h).
 *
 * The container: "DXBC", checksum, chunks. ISGN / OSGN (and their
 * ISG1 / OSG1 / OSG5 forms) are the signatures: semantic name + index ->
 * register. SHDR (SM4) / SHEX (SM5) is the code: a version token, the
 * length, then instructions whose operands are typed by the opcode -
 * float, signed, unsigned - over registers that hold raw 32-bit patterns.
 * The IR keeps the same model (ir.h: the IR_I* / IR_U* / IR_F* group work on
 * raw bits in the float registers), so the translation is nearly one to
 * one: comparisons produce 0xFFFFFFFF / 0 masks, `and` / `movc` consume
 * them, integers stay integers.
 *
 * Translated: the arithmetic, logic, comparison, conversion and bit
 * instructions of SM4 (add, mul, div, mad, min, max, dp2-4, sqrt, rsq, exp,
 * log, frc, round_*, rcp, mov, movc, sincos, deriv_*, lt/ge/eq/ne,
 * ilt/ige/ieq/ine/ult/uge, and/or/xor/not, iadd, ineg, imul, umul, imad,
 * umad, imin/imax/umin/umax, ishl/ishr/ushr, itof/utof/ftoi/ftou),
 * structured control flow (if / else / endif, loop / endloop, break(c),
 * continue(c), ret(c), discard), constant buffers (also indexed at run
 * time), immediate constant buffers, indexable temporaries, 2D and cube
 * textures with sample, sample_l, sample_b, sample_d, sample_c(_lz), ld,
 * resinfo, and the system values SV_Position (vertex output, pixel input),
 * SV_VertexID, SV_InstanceID, SV_IsFrontFace, SV_Target0-7, SV_Depth.
 *
 * Not translated (dxbc_translate fails with a message; d3d11.dll then
 * refuses the shader): geometry, hull, domain and compute shaders, switch /
 * case, call / label subroutines and interfaces, udiv, the bit-field
 * instructions of SM5 (bfi, ubfe, countbits, ...), f16 conversions, gather4,
 * sample offsets (aoffimmi), 1D / 3D / array / multisample / buffer
 * resources, clip and cull distances, coverage and depth-conservative
 * outputs, double precision.
 */
#include "dxbc_ir.h"
#include <stdarg.h>

enum { OP_ADD, OP_AND, OP_BREAK, OP_BREAKC, OP_CALL, OP_CALLC, OP_CASE, OP_CONTINUE, OP_CONTINUEC, OP_CUT, OP_DEFAULT, OP_DERIV_RTX, OP_DERIV_RTY, OP_DISCARD,
       OP_DIV, OP_DP2, OP_DP3, OP_DP4, OP_ELSE, OP_EMIT, OP_EMITTHENCUT, OP_ENDIF, OP_ENDLOOP, OP_ENDSWITCH, OP_EQ, OP_EXP, OP_FRC, OP_FTOI, OP_FTOU, OP_GE,
       OP_IADD, OP_IF, OP_IEQ, OP_IGE, OP_ILT, OP_IMAD, OP_IMAX, OP_IMIN, OP_IMUL, OP_INE, OP_INEG, OP_ISHL, OP_ISHR, OP_ITOF, OP_LABEL, OP_LD, OP_LD_MS, OP_LOG,
       OP_LOOP, OP_LT, OP_MAD, OP_MIN, OP_MAX, OP_CUSTOMDATA, OP_MOV, OP_MOVC, OP_MUL, OP_NE, OP_NOP, OP_NOT, OP_OR, OP_RESINFO, OP_RET, OP_RETC, OP_ROUND_NE,
       OP_ROUND_NI, OP_ROUND_PI, OP_ROUND_Z, OP_RSQ, OP_SAMPLE, OP_SAMPLE_C, OP_SAMPLE_C_LZ, OP_SAMPLE_L, OP_SAMPLE_D, OP_SAMPLE_B, OP_SQRT, OP_SWITCH, OP_SINCOS,
       OP_UDIV, OP_ULT, OP_UGE, OP_UMUL, OP_UMAD, OP_UMAX, OP_UMIN, OP_USHR, OP_UTOF, OP_XOR, OP_DCL_RESOURCE, OP_DCL_CONSTANT_BUFFER, OP_DCL_SAMPLER,
       OP_DCL_INDEX_RANGE, OP_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY, OP_DCL_GS_INPUT_PRIMITIVE, OP_DCL_MAX_OUTPUT_VERTEX_COUNT, OP_DCL_INPUT, OP_DCL_INPUT_SGV,
       OP_DCL_INPUT_SIV, OP_DCL_INPUT_PS, OP_DCL_INPUT_PS_SGV, OP_DCL_INPUT_PS_SIV, OP_DCL_OUTPUT, OP_DCL_OUTPUT_SGV, OP_DCL_OUTPUT_SIV, OP_DCL_TEMPS,
       OP_DCL_INDEXABLE_TEMP, OP_DCL_GLOBAL_FLAGS, OP_RESERVED0, OP_LOD, OP_GATHER4, OP_SAMPLE_POS, OP_SAMPLE_INFO,
       OP_DERIV_RTX_COARSE = 122, OP_DERIV_RTX_FINE, OP_DERIV_RTY_COARSE, OP_DERIV_RTY_FINE, OP_RCP = 129 };
enum { OT_TEMP, OT_INPUT, OT_OUTPUT, OT_INDEXABLE_TEMP, OT_IMM32, OT_IMM64, OT_SAMPLER, OT_RESOURCE, OT_CB, OT_ICB, OT_LABEL, OT_INPUT_PRIMITIVEID,
       OT_OUTPUT_DEPTH, OT_NULL };
enum { NAME_POSITION = 1, NAME_VERTEX_ID = 6, NAME_PRIMITIVE_ID = 7, NAME_INSTANCE_ID = 8, NAME_IS_FRONT_FACE = 9 };

typedef struct { int reg; u8 swz, neg, abs; } S;
typedef struct O {
    int type, ncomp, dim, mod;
    u8 swz, mask;
    u32 idx[3]; int has_rel[3]; S rel[3];
    u32 imm[4];
} O;
typedef struct { int kind, inst, else_inst; } ctl;

typedef struct T {
    irb b;
    const u32 *tok; int ntok, slot_base;
    dxbc_shader *sh;
    char *err; int errlen, failed;
    int temp_base, ntemps;
    int in_reg[DXBC_MAX_REGS], out_reg[DXBC_MAX_REGS], color_reg[8], depth_reg;
    struct { int base, count; } xtemp[16];                  /* indexable temporaries */
    int icb_base, icb_count;
    u8 res_target[128];                                      /* PGL_TEX_* per t#, 0xFF = not declared / unsupported */
    u8 samp_cmp[16];
    ctl cs[32]; int ncs;
} T;

static void fail(T *t, const char *fmt, ...)
{
    if (t->failed) return;
    t->failed = 1;
    if (t->err && t->errlen > 0) { va_list ap; va_start(ap, fmt); extern int pgl_vsnprintf(char *, size_t, const char *, va_list); pgl_vsnprintf(t->err, (size_t)t->errlen, fmt, ap); va_end(ap); }
}

/* ---- the container ---- */
static const u8 *find_chunk(const u8 *blob, size_t size, const char *fourcc, u32 *len)
{
    if (size < 32 || memcmp(blob, "DXBC", 4)) return NULL;
    u32 total, n;
    memcpy(&total, blob + 24, 4); memcpy(&n, blob + 28, 4);
    if (total > size || n > 64 || 32 + (size_t)n * 4 > size) return NULL;
    for (u32 i = 0; i < n; i++) {
        u32 off, sz;
        memcpy(&off, blob + 32 + i * 4, 4);
        if ((size_t)off + 8 > size) return NULL;
        memcpy(&sz, blob + off + 4, 4);
        if ((size_t)off + 8 + sz > size) return NULL;
        if (!memcmp(blob + off, fourcc, 4)) { *len = sz; return blob + off + 8; }
    }
    return NULL;
}
static const u32 *find_code(const void *blob, size_t size, u32 *ntok)
{
    u32 len = 0;
    const u8 *c = find_chunk(blob, size, "SHEX", &len);
    if (!c) c = find_chunk(blob, size, "SHDR", &len);
    if (!c || len < 8 || ((uintptr_t)c & 3)) return NULL;
    const u32 *t = (const u32 *)c;
    if (t[1] < 2 || t[1] > len / 4) return NULL;
    *ntok = t[1];
    return t;
}
int dxbc_type(const void *blob, size_t size)
{
    u32 n;
    const u32 *t = blob ? find_code(blob, size, &n) : NULL;
    return t ? (int)(t[0] >> 16) : -1;
}
static int read_sig(const u8 *blob, size_t size, const char *a, const char *b, const char *c, dxbc_sig *out)
{
    u32 len = 0;
    int esize = 24, skip = 0;
    const u8 *s = find_chunk(blob, size, a, &len);
    if (!s && b) { s = find_chunk(blob, size, b, &len); esize = 32; skip = 4; }       /* ISG1 / OSG1: stream first, min precision last */
    if (!s && c) { s = find_chunk(blob, size, c, &len); esize = 28; skip = 4; }       /* OSG5: stream first */
    if (!s || len < 8) return 0;
    u32 n;
    memcpy(&n, s, 4);
    if (n > DXBC_MAX_REGS || 8 + (size_t)n * esize > len) return 0;
    for (u32 i = 0; i < n; i++) {
        const u8 *e = s + 8 + i * esize + skip;
        u32 name, idx, sv, reg;
        memcpy(&name, e, 4); memcpy(&idx, e + 4, 4); memcpy(&sv, e + 8, 4); memcpy(&reg, e + 16, 4);
        memset(&out[i], 0, sizeof out[i]);
        if (name < len) { size_t k = 0; while (k < sizeof out[i].name - 1 && name + k < len && s[name + k]) { out[i].name[k] = (char)s[name + k]; k++; } }
        out[i].index = (u8)idx; out[i].sysval = (u8)sv; out[i].reg = (u8)reg; out[i].mask = e[20];
    }
    return (int)n;
}

/* ---- registers and operands ---- */
static int temp_new(T *t) { return irb_reg(&t->b, 1); }
static S s_reg(int reg) { S s = { reg, SWZ_XYZW, 0, 0 }; return s; }
static S s_x(S a) { a.swz = (u8)(SWZ(a.swz, 0) * 0x55); return a; }

static S kbits(T *t, u32 a, u32 b, u32 c, u32 d) { u32 v[4] = { a, b, c, d }; return s_reg(irb_const_bits(&t->b, v)); }
static S kf(T *t, float f) { return s_reg(irb_const(&t->b, f, f, f, f)); }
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

static void operand(T *t, int *pos, O *o);
static void rd_index(T *t, int *pos, O *o, int i, int rep)
{
    o->idx[i] = 0; o->has_rel[i] = 0;
    if (rep == 0 || rep == 3) o->idx[i] = t->tok[(*pos)++];
    else if (rep == 1 || rep == 4) { o->idx[i] = t->tok[*pos]; *pos += 2; }
    if (rep >= 2) {
        O r;
        operand(t, pos, &r);
        if (r.type != OT_TEMP && r.type != OT_INPUT) { fail(t, "relative index through operand type %d", r.type); return; }
        int reg = r.type == OT_TEMP ? t->temp_base + (int)r.idx[0] : (r.idx[0] < DXBC_MAX_REGS ? t->in_reg[r.idx[0]] : -1);
        if (reg < 0 || (r.type == OT_TEMP && (int)r.idx[0] >= t->ntemps)) { fail(t, "relative index register"); return; }
        o->rel[i] = s_reg(reg); o->rel[i].swz = (u8)(SWZ(r.swz, 0) * 0x55);
        o->has_rel[i] = 1;
    }
}
static void rd_operand(T *t, int *pos, O *o)        /* the operand's tokens before its indices */
{
    memset(o, 0, sizeof *o);
    if (*pos >= t->ntok) { fail(t, "the byte code ends inside an instruction"); o->type = OT_NULL; return; }
    u32 tk = t->tok[(*pos)++];
    o->ncomp = (int)(tk & 3);
    int sel = (int)((tk >> 2) & 3);
    o->swz = SWZ_XYZW; o->mask = 15;
    if (o->ncomp == 2) {
        if (sel == 0) o->mask = (u8)((tk >> 4) & 15);
        else if (sel == 1) o->swz = (u8)((tk >> 4) & 255);
        else o->swz = (u8)(((tk >> 4) & 3) * 0x55);
    } else if (o->ncomp == 1) { o->mask = 1; o->swz = 0; }
    o->type = (int)((tk >> 12) & 255); o->dim = (int)((tk >> 20) & 3);
    while (tk & 0x80000000u) {
        if (*pos >= t->ntok) { fail(t, "the byte code ends inside an operand"); return; }
        tk = t->tok[(*pos)++];
        if ((tk & 63) == 1) o->mod = (int)((tk >> 6) & 255);
    }
    if (o->type == OT_IMM32) {
        int n = o->ncomp == 1 ? 1 : 4;
        for (int i = 0; i < n; i++) o->imm[i] = t->tok[(*pos)++];
        if (n == 1) o->imm[1] = o->imm[2] = o->imm[3] = o->imm[0];
        return;
    }
    if (o->type == OT_IMM64) { fail(t, "double precision is not supported"); return; }
    return;
}
/* operand header and indices: the index representations live in the first token, so parse in one place */
static void operand(T *t, int *pos, O *o)
{
    u32 tk = *pos < t->ntok ? t->tok[*pos] : 0;
    rd_operand(t, pos, o);
    for (int i = 0; i < o->dim && !t->failed; i++) rd_index(t, pos, o, i, (int)((tk >> (22 + 3 * i)) & 7));
}

static int cb_slot(T *t, int cb, int idx)
{
    if (cb < 0 || cb >= DXBC_MAX_CB || !t->sh->cb[cb].size) { fail(t, "constant buffer cb%d is not declared", cb); return t->slot_base; }
    if (idx < 0 || idx >= t->sh->cb[cb].size) { fail(t, "cb%d[%d] is outside the declared size", cb, idx); return t->slot_base; }
    return t->slot_base + t->sh->cb[cb].base + idx;
}
/* a source operand as an IR source; integer: the operand's modifier is integer negation */
static S src(T *t, const O *o, int integer)
{
    S s = s_reg(0);
    switch (o->type) {
    case OT_TEMP: if ((int)o->idx[0] >= t->ntemps) { fail(t, "r%u is not declared", o->idx[0]); break; } s = s_reg(t->temp_base + (int)o->idx[0]); break;
    case OT_INPUT:
        if (o->idx[0] >= DXBC_MAX_REGS || t->in_reg[o->idx[0]] < 0) { fail(t, "input v%u is not declared", o->idx[0]); break; }
        s = s_reg(t->in_reg[o->idx[0]]);
        break;
    case OT_IMM32: s = kbits(t, o->imm[0], o->imm[1], o->imm[2], o->imm[3]); break;
    case OT_CB:
        if (!o->has_rel[1]) { s = s_reg(irb_uniform(&t->b, cb_slot(t, (int)o->idx[0], (int)o->idx[1]))); break; }
        {   /* cb#[imm + r.c]: an indexed load */
            int cb = (int)o->idx[0], base = cb_slot(t, cb, (int)o->idx[1]);
            S fi = tmp_op(t, IR_ITOF, 1, &o->rel[1], NULL, NULL);
            int r = temp_new(t);
            ir_inst *q = raw(t, IR_LDU, r, 15, &fi, NULL, NULL);
            q->imm = base; q->imm2 = cb >= 0 && cb < DXBC_MAX_CB ? t->sh->cb[cb].size - (int)o->idx[1] : 1; q->imm3 = 1;
            s = s_reg(r);
        }
        break;
    case OT_ICB: case OT_INDEXABLE_TEMP: {
        int base, count, ii = o->type == OT_ICB ? 0 : 1;
        if (o->type == OT_ICB) { base = t->icb_base; count = t->icb_count; }
        else { if (o->idx[0] >= 16 || !t->xtemp[o->idx[0]].count) { fail(t, "x%u is not declared", o->idx[0]); break; } base = t->xtemp[o->idx[0]].base; count = t->xtemp[o->idx[0]].count; }
        if ((int)o->idx[ii] >= count) { fail(t, "array index out of range"); break; }
        if (!o->has_rel[ii]) { s = s_reg(base + (int)o->idx[ii]); break; }
        S fi = tmp_op(t, IR_ITOF, 1, &o->rel[ii], NULL, NULL);
        int r = temp_new(t);
        ir_inst *q = raw(t, IR_LDA, r, 15, &fi, NULL, NULL);
        q->imm = base + (int)o->idx[ii]; q->imm2 = count - (int)o->idx[ii]; q->imm3 = 1;
        s = s_reg(r);
        break;
    }
    default: fail(t, "source operand type %d is not supported", o->type); break;
    }
    s.swz = o->swz;
    if (o->mod) {
        if (integer) {
            if (o->mod != 1) { fail(t, "abs modifier on an integer operand"); return s; }
            s = tmp_op(t, IR_INEG, 15, &s, NULL, NULL);
        } else { s.neg = (o->mod & 1) != 0; s.abs = (o->mod & 2) != 0; }
    }
    return s;
}
/* store op(a, b, c) into a destination operand */
static void out(T *t, int op, const O *d, int sat, const S *a, const S *b, const S *c)
{
    int reg = -1, wm = d->mask;
    switch (d->type) {
    case OT_NULL: return;
    case OT_TEMP: if ((int)d->idx[0] >= t->ntemps) { fail(t, "r%u is not declared", d->idx[0]); return; } reg = t->temp_base + (int)d->idx[0]; break;
    case OT_OUTPUT:
        if (t->sh->type == DXBC_PIXEL) { if (d->idx[0] >= 8) { fail(t, "output o%u", d->idx[0]); return; } if (t->color_reg[d->idx[0]] < 0) t->color_reg[d->idx[0]] = temp_new(t); reg = t->color_reg[d->idx[0]]; }
        else { if (d->idx[0] >= DXBC_MAX_REGS) { fail(t, "output o%u", d->idx[0]); return; } if (t->out_reg[d->idx[0]] < 0) t->out_reg[d->idx[0]] = temp_new(t); reg = t->out_reg[d->idx[0]]; }
        break;
    case OT_OUTPUT_DEPTH: if (t->depth_reg < 0) t->depth_reg = temp_new(t); reg = t->depth_reg; wm = 1; t->b.writes_depth = 1; break;
    case OT_INDEXABLE_TEMP: {
        if (d->idx[0] >= 16 || !t->xtemp[d->idx[0]].count || (int)d->idx[1] >= t->xtemp[d->idx[0]].count) { fail(t, "x%u index", d->idx[0]); return; }
        int base = t->xtemp[d->idx[0]].base, count = t->xtemp[d->idx[0]].count;
        if (!d->has_rel[1]) { reg = base + (int)d->idx[1]; break; }
        S v = tmp_op(t, op, wm, a, b, c);
        if (sat) t->b.code[t->b.n - 1].mod |= MOD_SAT;
        S fi = tmp_op(t, IR_ITOF, 1, &d->rel[1], NULL, NULL);
        ir_inst *q = raw(t, IR_STA, 0, wm, &fi, &v, NULL);
        q->imm = base + (int)d->idx[1]; q->imm2 = count - (int)d->idx[1]; q->imm3 = 1;
        return;
    }
    default: fail(t, "destination operand type %d is not supported", d->type); return;
    }
    if (!wm) return;
    ir_inst *q = raw(t, op, reg, wm, a, b, c);
    if (sat) q->mod |= MOD_SAT;
}
/* result in a temporary whose layout is xyzw, written through the destination mask (per-component sources: destination component c reads temp.c) */
static void out_tmp(T *t, const O *d, int sat, S v) { out(t, IR_MOV, d, sat, &v, NULL, NULL); }

/* ---- control flow ---- */
static void push(T *t, int kind, int inst) { if (t->ncs >= 32) { fail(t, "control flow nested too deeply"); return; } t->cs[t->ncs].kind = kind; t->cs[t->ncs].inst = inst; t->cs[t->ncs].else_inst = -1; t->ncs++; }
static void emit_if(T *t, S cond) { cond = s_x(cond); int i = t->b.n; raw(t, IR_IF, 0, 0, &cond, NULL, NULL); push(t, IR_IF, i); }
static void emit_endif(T *t)
{
    if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_IF) { fail(t, "endif without if"); return; }
    ctl *c = &t->cs[--t->ncs];
    int end = t->b.n;
    irb_emit(&t->b, IR_ENDIF);
    t->b.code[c->inst].imm = c->else_inst >= 0 ? c->else_inst : end; t->b.code[c->inst].imm2 = end;
    if (c->else_inst >= 0) t->b.code[c->else_inst].imm = end;
}
/* the condition of if / breakc / continuec / retc / discard as "non-zero means act" */
static S cond_nz(T *t, const O *o, int nonzero)
{
    S c = s_x(src(t, o, 1));
    if (nonzero) return c;
    S z = kbits(t, 0, 0, 0, 0);
    return tmp_op(t, IR_IEQ, 1, &c, &z, NULL);
}

static int pair_slot(T *t, int tex, int samp, int compare)
{
    dxbc_shader *sh = t->sh;
    if (tex < 0 || tex >= 128 || t->res_target[tex] == 0xFF) { fail(t, "texture t%d is not declared as a 2D or cube texture", tex); return t->slot_base; }
    for (int i = 0; i < sh->npairs; i++) if (sh->pair[i].tex == tex && sh->pair[i].samp == samp) return sh->pair[i].slot;
    if (sh->npairs >= DXBC_MAX_PAIRS) { fail(t, "more than %d texture / sampler pairs", DXBC_MAX_PAIRS); return t->slot_base; }
    int i = sh->npairs++;
    sh->pair[i].tex = (u8)tex; sh->pair[i].samp = (u8)samp; sh->pair[i].target = t->res_target[tex]; sh->pair[i].compare = (u8)compare;
    sh->pair[i].slot = t->slot_base + sh->nslots++;
    return sh->pair[i].slot;
}

static int translate(T *t)
{
    int pos = 2;
    /* the uniform slots of the pairs come after the constant buffers: declarations first */
    while (pos < t->ntok && !t->failed) {
        u32 tk = t->tok[pos];
        int op = (int)(tk & 0x7FF), len = (int)((tk >> 24) & 0x7F), p = pos + 1;
        if (op == OP_CUSTOMDATA) {
            len = (int)t->tok[pos + 1];
            if (len < 2 || pos + len > t->ntok) { fail(t, "custom data"); break; }
            if ((tk >> 11) == 3) {                               /* the immediate constant buffer */
                int n = (len - 2) / 4;
                t->icb_base = irb_reg(&t->b, 0); t->icb_count = n;
                /* consecutive registers: one constant each (not shared, so the array is contiguous) */
                if (t->b.nconsts + n > t->b.ccap) { t->b.ccap = t->b.nconsts + n + 32; t->b.consts = realloc(t->b.consts, sizeof(ir_const) * (size_t)t->b.ccap); }
                for (int i = 0; i < n; i++) { ir_const *c = &t->b.consts[t->b.nconsts++]; c->reg = (u16)irb_reg(&t->b, 1); memcpy(c->v, &t->tok[pos + 2 + i * 4], 16); }
            }
            pos += len;
            continue;
        }
        if (len < 1 || pos + len > t->ntok) { fail(t, "instruction length"); break; }
        while (tk & 0x80000000u) { tk = t->tok[p++]; }           /* extended opcode tokens (sample offsets...) */
        O o;
        switch (op) {
        case OP_DCL_TEMPS: t->ntemps = (int)t->tok[p]; t->temp_base = irb_reg(&t->b, t->ntemps); break;
        case OP_DCL_INDEXABLE_TEMP: {
            u32 i = t->tok[p], n = t->tok[p + 1];
            if (i >= 16 || n > 4096) { fail(t, "indexable temporary"); break; }
            t->xtemp[i].count = (int)n; t->xtemp[i].base = irb_reg(&t->b, (int)n);
            break;
        }
        case OP_DCL_CONSTANT_BUFFER: {
            operand(t, &p, &o);
            if (o.idx[0] >= DXBC_MAX_CB || o.idx[1] > 4096) { fail(t, "constant buffer cb%u[%u]", o.idx[0], o.idx[1]); break; }
            t->sh->cb[o.idx[0]].size = (int)o.idx[1]; t->sh->cb[o.idx[0]].base = t->sh->nslots; t->sh->nslots += (int)o.idx[1];
            break;
        }
        case OP_DCL_RESOURCE: {
            int dim = (int)((t->tok[pos] >> 11) & 31);
            operand(t, &p, &o);
            if (o.idx[0] < 128) t->res_target[o.idx[0]] = dim == 3 ? PGL_TEX_2D : dim == 6 ? PGL_TEX_CUBE : 0xFF;
            break;
        }
        case OP_DCL_SAMPLER: operand(t, &p, &o); if (o.idx[0] < 16) t->samp_cmp[o.idx[0]] = (u8)(((t->tok[pos] >> 11) & 15) == 1); break;
        case OP_DCL_INPUT: case OP_DCL_INPUT_SGV: case OP_DCL_INPUT_SIV: case OP_DCL_INPUT_PS: case OP_DCL_INPUT_PS_SGV: case OP_DCL_INPUT_PS_SIV: {
            operand(t, &p, &o);
            int name = (op == OP_DCL_INPUT || op == OP_DCL_INPUT_PS) ? 0 : (int)t->tok[p];
            dxbc_shader *sh = t->sh;
            if (o.type != OT_INPUT) { if (o.type == OT_INPUT_PRIMITIVEID) fail(t, "SV_PrimitiveID is not supported"); else fail(t, "input declaration of operand type %d", o.type); break; }
            u32 r = o.idx[0];
            if (r >= DXBC_MAX_REGS) { fail(t, "input v%u", r); break; }
            if (t->in_reg[r] >= 0) break;                        /* declared in pieces (v1.xy, v1.zw): one register */
            if (sh->type == DXBC_VERTEX) {
                if (name == NAME_VERTEX_ID || name == NAME_INSTANCE_ID) {
                    int rawr = irb_reg(&t->b, 1), reg = irb_reg(&t->b, 1);
                    sh->in[sh->nin].reg = (u16)rawr; sh->in[sh->nin].src = (u8)(name == NAME_VERTEX_ID ? PGL_ATTR_VERTEXID : PGL_ATTR_INSTANCEID); sh->nin++;
                    S s = s_x(s_reg(rawr));
                    raw(t, IR_FTOI, reg, 15, &s, NULL, NULL);    /* the driver hands the ids over as floats */
                    t->in_reg[r] = reg;
                } else {
                    if (r >= 16) { fail(t, "vertex shader input v%u: more than 16 input registers", r); break; }
                    int reg = irb_reg(&t->b, 1);
                    sh->in[sh->nin].reg = (u16)reg; sh->in[sh->nin].src = (u8)r; sh->nin++;
                    t->in_reg[r] = reg;
                }
            } else {
                int interp = (int)((t->tok[pos] >> 11) & 15);
                int reg = irb_reg(&t->b, 1);
                if (name == NAME_POSITION) {                     /* SV_Position: window x, y, depth, and w (not 1 / w) */
                    int rawr = irb_reg(&t->b, 1);
                    sh->ps_in[sh->nps_in].reg = (u16)rawr; sh->ps_in[sh->nps_in].src = PGL_FIN_FRAGCOORD; sh->ps_in[sh->nps_in].flags = 0; sh->nps_in++;
                    S s = s_reg(rawr);
                    raw(t, IR_MOV, reg, 7, &s, NULL, NULL);
                    raw(t, IR_RCP, reg, 8, &s, NULL, NULL);
                } else if (name == NAME_IS_FRONT_FACE) {
                    int rawr = irb_reg(&t->b, 1);
                    sh->ps_in[sh->nps_in].reg = (u16)rawr; sh->ps_in[sh->nps_in].src = PGL_FIN_FACING; sh->ps_in[sh->nps_in].flags = 0; sh->nps_in++;
                    S s = s_x(s_reg(rawr)), z = kf(t, 0);
                    raw(t, IR_FNE, reg, 15, &s, &z, NULL);
                } else if (name) { fail(t, "pixel shader system value %d is not supported", name); break; }
                else {
                    sh->ps_in[sh->nps_in].reg = (u16)reg; sh->ps_in[sh->nps_in].src = (s16)r;
                    sh->ps_in[sh->nps_in].flags = (u8)(interp == 1 ? PGL_VARY_FLAT : (interp == 4 || interp == 5) ? PGL_VARY_NOPERSP : 0);
                    sh->nps_in++;
                }
                t->in_reg[r] = reg;
            }
            break;
        }
        case OP_DCL_OUTPUT_SIV: case OP_DCL_OUTPUT_SGV: {
            operand(t, &p, &o);
            int name = (int)t->tok[p];
            if (o.type == OT_OUTPUT && o.idx[0] < DXBC_MAX_REGS && t->sh->type == DXBC_VERTEX) {
                if (t->out_reg[o.idx[0]] < 0) t->out_reg[o.idx[0]] = temp_new(t);
                if (name == NAME_POSITION) t->sh->pos_reg = t->out_reg[o.idx[0]];
            }
            break;
        }
        default: break;
        }
        pos += len;
    }
    if (t->failed) return 0;

    /* the code */
    pos = 2;
    while (pos < t->ntok && !t->failed) {
        u32 tk = t->tok[pos];
        int op = (int)(tk & 0x7FF), len = (int)((tk >> 24) & 0x7F), p = pos + 1, sat = (int)((tk >> 13) & 1), nz = (int)((tk >> 18) & 1);
        if (op == OP_CUSTOMDATA) { pos += (int)t->tok[pos + 1]; continue; }
        int next = pos + len;
        pos = next;
        {
            u32 e = tk;
            while (e & 0x80000000u) { e = t->tok[p++]; if ((e & 63) == 1 && ((e >> 9) & 0xFFF)) fail(t, "texel offsets (aoffimmi) are not supported"); }
        }
        if ((op >= OP_DCL_RESOURCE && op <= OP_DCL_GLOBAL_FLAGS) || op == OP_NOP) continue;
        if (op > OP_RCP || (op > OP_SAMPLE_INFO && op < OP_DERIV_RTX_COARSE) || (op > OP_DERIV_RTY_FINE && op < OP_RCP)) { fail(t, "instruction %d is not supported", op); break; }
        O d, d2, a, b, c, e;
        S sa, sb, sc;
        #define UN(irop, integer) do { operand(t, &p, &d); operand(t, &p, &a); sa = src(t, &a, integer); out(t, irop, &d, sat, &sa, NULL, NULL); } while (0)
        #define BIN(irop, integer) do { operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b); sa = src(t, &a, integer); sb = src(t, &b, integer); out(t, irop, &d, sat, &sa, &sb, NULL); } while (0)
        #define TRI(irop, integer) do { operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b); operand(t, &p, &c); sa = src(t, &a, integer); sb = src(t, &b, integer); sc = src(t, &c, integer); out(t, irop, &d, sat, &sa, &sb, &sc); } while (0)
        switch (op) {
        case OP_ADD: BIN(IR_ADD, 0); break;
        case OP_MUL: BIN(IR_MUL, 0); break;
        case OP_DIV: BIN(IR_DIV, 0); break;
        case OP_MIN: BIN(IR_MIN, 0); break;
        case OP_MAX: BIN(IR_MAX, 0); break;
        case OP_MAD: TRI(IR_MAD, 0); break;
        case OP_DP2: BIN(IR_DP2, 0); break;
        case OP_DP3: BIN(IR_DP3, 0); break;
        case OP_DP4: BIN(IR_DP4, 0); break;
        case OP_MOV: UN(IR_MOV, 0); break;
        case OP_SQRT: UN(IR_SQRT, 0); break;
        case OP_RSQ: UN(IR_RSQ, 0); break;
        case OP_RCP: UN(IR_RCP, 0); break;
        case OP_EXP: UN(IR_EXP2, 0); break;
        case OP_LOG: UN(IR_LOG2, 0); break;
        case OP_FRC: UN(IR_FRACT, 0); break;
        case OP_ROUND_NE: UN(IR_ROUNDEVEN, 0); break;
        case OP_ROUND_NI: UN(IR_FLOOR, 0); break;
        case OP_ROUND_PI: UN(IR_CEIL, 0); break;
        case OP_ROUND_Z: UN(IR_TRUNC, 0); break;
        case OP_DERIV_RTX: case OP_DERIV_RTX_COARSE: case OP_DERIV_RTX_FINE: UN(IR_DDX, 0); break;
        case OP_DERIV_RTY: case OP_DERIV_RTY_COARSE: case OP_DERIV_RTY_FINE: UN(IR_DDY, 0); break;
        case OP_LT: BIN(IR_FLT, 0); break;
        case OP_GE: BIN(IR_FGE, 0); break;
        case OP_EQ: BIN(IR_FEQ, 0); break;
        case OP_NE: BIN(IR_FNE, 0); break;
        case OP_ILT: BIN(IR_ILT, 1); break;
        case OP_IGE: BIN(IR_IGE, 1); break;
        case OP_IEQ: BIN(IR_IEQ, 1); break;
        case OP_INE: BIN(IR_INE, 1); break;
        case OP_ULT: BIN(IR_ULT, 1); break;
        case OP_UGE: BIN(IR_UGE, 1); break;
        case OP_AND: BIN(IR_IAND, 1); break;
        case OP_OR: BIN(IR_IOR, 1); break;
        case OP_XOR: BIN(IR_IXOR, 1); break;
        case OP_NOT: UN(IR_INOT, 1); break;
        case OP_IADD: BIN(IR_IADD, 1); break;
        case OP_INEG: UN(IR_INEG, 1); break;
        case OP_IMIN: BIN(IR_IMIN, 1); break;
        case OP_IMAX: BIN(IR_IMAX, 1); break;
        case OP_UMIN: BIN(IR_UMIN, 1); break;
        case OP_UMAX: BIN(IR_UMAX, 1); break;
        case OP_ISHL: BIN(IR_ISHL, 1); break;
        case OP_ISHR: BIN(IR_ISHR, 1); break;
        case OP_USHR: BIN(IR_USHR, 1); break;
        case OP_ITOF: UN(IR_ITOF, 1); break;
        case OP_UTOF: UN(IR_UTOF, 1); break;
        case OP_FTOI: UN(IR_FTOI, 0); break;
        case OP_FTOU: UN(IR_FTOU, 0); break;
        case OP_MOVC:                                               /* the condition is raw bits; the two values keep float modifiers */
            operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b); operand(t, &p, &c);
            sa = src(t, &a, 1); sb = src(t, &b, 0); sc = src(t, &c, 0);
            out(t, IR_MOVC, &d, sat, &sa, &sb, &sc);
            break;
        case OP_IMUL: case OP_UMUL:                                  /* (high, low) = a * b: only the low half */
            operand(t, &p, &d); operand(t, &p, &d2); operand(t, &p, &a); operand(t, &p, &b);
            if (d.type != OT_NULL) { fail(t, "the high half of imul / umul is not supported"); break; }
            sa = src(t, &a, 1); sb = src(t, &b, 1);
            out(t, IR_IMUL, &d2, 0, &sa, &sb, NULL);
            break;
        case OP_IMAD: case OP_UMAD: {
            operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b); operand(t, &p, &c);
            sa = src(t, &a, 1); sb = src(t, &b, 1); sc = src(t, &c, 1);
            /* per destination component: a temporary laid out like the destination */
            int r = temp_new(t);
            raw(t, IR_IMUL, r, d.mask, &sa, &sb, NULL);
            S m = s_reg(r);
            out(t, IR_IADD, &d, 0, &m, &sc, NULL);
            break;
        }
        case OP_SINCOS:
            operand(t, &p, &d); operand(t, &p, &d2); operand(t, &p, &a);
            sa = src(t, &a, 0);
            if (sa.reg == (d.type == OT_TEMP ? t->temp_base + (int)d.idx[0] : -1)) sa = tmp_op(t, IR_MOV, 15, &sa, NULL, NULL);   /* the sine must not clobber the cosine's input */
            out(t, IR_SIN, &d, sat, &sa, NULL, NULL);
            out(t, IR_COS, &d2, sat, &sa, NULL, NULL);
            break;
        /* ---- control flow ---- */
        case OP_IF: operand(t, &p, &a); emit_if(t, cond_nz(t, &a, nz)); break;
        case OP_ELSE:
            if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_IF) { fail(t, "else without if"); break; }
            t->cs[t->ncs - 1].else_inst = t->b.n;
            irb_emit(&t->b, IR_ELSE);
            break;
        case OP_ENDIF: emit_endif(t); break;
        case OP_LOOP: push(t, IR_LOOP, t->b.n); irb_emit(&t->b, IR_LOOP); break;
        case OP_ENDLOOP: {
            if (t->ncs < 1 || t->cs[t->ncs - 1].kind != IR_LOOP) { fail(t, "endloop without loop"); break; }
            ctl *cf = &t->cs[--t->ncs];
            int join = t->b.n;
            irb_emit(&t->b, IR_CONTJOIN);
            int end = t->b.n;
            irb_emit(&t->b, IR_ENDLOOP)->imm = cf->inst;
            t->b.code[cf->inst].imm = end; t->b.code[cf->inst].imm2 = join;
            break;
        }
        case OP_BREAK: irb_emit(&t->b, IR_BRK); break;
        case OP_BREAKC: { operand(t, &p, &a); S cnd = cond_nz(t, &a, !nz); raw(t, IR_BRKIF, 0, 0, &cnd, NULL, NULL); break; }    /* BRKIF leaves where its operand is zero */
        case OP_CONTINUE: irb_emit(&t->b, IR_CONT); break;
        case OP_CONTINUEC: operand(t, &p, &a); emit_if(t, cond_nz(t, &a, nz)); irb_emit(&t->b, IR_CONT); emit_endif(t); break;
        case OP_RET: if (pos < t->ntok || t->ncs) irb_emit(&t->b, IR_RET); break;
        case OP_RETC: operand(t, &p, &a); emit_if(t, cond_nz(t, &a, nz)); irb_emit(&t->b, IR_RET); emit_endif(t); break;
        case OP_DISCARD: { operand(t, &p, &a); S cnd = cond_nz(t, &a, nz); raw(t, IR_KILLIF, 0, 0, &cnd, NULL, NULL); break; }
        /* ---- textures ---- */
        case OP_SAMPLE: case OP_SAMPLE_L: case OP_SAMPLE_B: case OP_SAMPLE_D: case OP_SAMPLE_C: case OP_SAMPLE_C_LZ: {
            operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b); operand(t, &p, &c);     /* dst, coordinate, texture, sampler */
            if (b.type != OT_RESOURCE || c.type != OT_SAMPLER) { fail(t, "sample operands"); break; }
            int cmp = op == OP_SAMPLE_C || op == OP_SAMPLE_C_LZ;
            int slot = pair_slot(t, (int)b.idx[0], (int)c.idx[0], cmp);
            if (t->failed) break;
            int target = t->res_target[b.idx[0]];
            S co = src(t, &a, 0), x1 = s_reg(0), x2 = s_reg(0);
            int irop = IR_TEX;
            if (op == OP_SAMPLE_L) { operand(t, &p, &e); x1 = s_x(src(t, &e, 0)); irop = IR_TXL; }
            else if (op == OP_SAMPLE_B) { operand(t, &p, &e); x1 = s_x(src(t, &e, 0)); irop = IR_TXB; }
            else if (op == OP_SAMPLE_D) { operand(t, &p, &e); x1 = src(t, &e, 0); if (x1.neg || x1.abs) x1 = tmp_op(t, IR_MOV, 15, &x1, NULL, NULL); operand(t, &p, &e); x2 = src(t, &e, 0); irop = IR_TXD; }
            else if (cmp) {                                      /* the reference value rides in the coordinate (z; w for cubes) */
                operand(t, &p, &e);
                S ref = s_x(src(t, &e, 0));
                int r = temp_new(t);
                raw(t, IR_MOV, r, target == PGL_TEX_CUBE ? 7 : 3, &co, NULL, NULL);
                raw(t, IR_MOV, r, target == PGL_TEX_CUBE ? 8 : 4, &ref, NULL, NULL);
                co = s_reg(r);
                target |= PGL_TEX_SHADOW;
                if (op == OP_SAMPLE_C_LZ) { x1 = kf(t, 0); irop = IR_TXL; }
            }
            int r = temp_new(t);
            ir_inst *q = raw(t, irop, r, 15, &co, &x1, irop == IR_TXD ? &x2 : NULL);
            q->imm = slot; q->imm2 = target;
            S res = s_reg(r);
            res.swz = b.swz;
            out_tmp(t, &d, sat, res);
            break;
        }
        case OP_LD: {
            operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b);                         /* dst, integer coordinate (mip in w), texture */
            if (b.type != OT_RESOURCE) { fail(t, "ld operands"); break; }
            int slot = pair_slot(t, (int)b.idx[0], 255, 0);
            if (t->failed) break;
            S co = src(t, &a, 1), lod = co;
            lod.swz = (u8)(SWZ(co.swz, 3) * 0x55);
            int r = temp_new(t);
            ir_inst *q = raw(t, IR_TXF, r, 15, &co, &lod, NULL);
            q->imm = slot; q->imm2 = t->res_target[b.idx[0]] | PGL_TEX_INTCOORD;
            S res = s_reg(r);
            res.swz = b.swz;
            out_tmp(t, &d, sat, res);
            break;
        }
        case OP_RESINFO: {
            int rtype = (int)((tk >> 11) & 3);                   /* 0 float, 1 1 / float, 2 uint */
            operand(t, &p, &d); operand(t, &p, &a); operand(t, &p, &b);                         /* dst, mip level, texture */
            if (b.type != OT_RESOURCE) { fail(t, "resinfo operands"); break; }
            int slot = pair_slot(t, (int)b.idx[0], 255, 0);
            if (t->failed) break;
            S lv = s_x(src(t, &a, 1));
            int r = temp_new(t);
            ir_inst *q = raw(t, IR_TXS, r, 15, &lv, NULL, NULL);
            q->imm = slot; q->imm2 = t->res_target[b.idx[0]] | PGL_TEX_INTCOORD;
            S res = s_reg(r);
            if (rtype != 2) { raw(t, IR_ITOF, r, 15, &res, NULL, NULL); if (rtype == 1) raw(t, IR_RCP, r, 3, &res, NULL, NULL); }
            res.swz = b.swz;
            out_tmp(t, &d, 0, res);
            break;
        }
        default: fail(t, "instruction %d is not supported", op); break;
        }
        #undef UN
        #undef BIN
        #undef TRI
    }
    if (!t->failed && t->ncs) fail(t, "unterminated if / loop");
    return !t->failed;
}

int dxbc_translate(const void *blob, size_t size, int slot_base, dxbc_shader *sh, char *err, int errlen)
{
    memset(sh, 0, sizeof *sh);
    if (err && errlen) err[0] = 0;
    T *t = pgl_zalloc(sizeof *t);
    t->err = err; t->errlen = errlen; t->sh = sh; t->slot_base = slot_base;
    u32 ntok = 0;
    const u32 *code = blob ? find_code(blob, size, &ntok) : NULL;
    if (!code) { fail(t, "not a DXBC container with a SHDR / SHEX chunk"); free(t); return 0; }
    t->tok = code; t->ntok = (int)ntok;
    sh->type = (int)(code[0] >> 16); sh->major = (int)((code[0] >> 4) & 15); sh->minor = (int)(code[0] & 15);
    static const char *const kinds[] = { "pixel", "vertex", "geometry", "hull", "domain", "compute" };
    if (sh->type != DXBC_PIXEL && sh->type != DXBC_VERTEX) fail(t, "%s shaders are not supported", sh->type < 6 ? kinds[sh->type] : "these");
    else if (sh->major < 4 || sh->major > 5) fail(t, "shader model %d.%d", sh->major, sh->minor);
    sh->nisgn = read_sig(blob, size, "ISGN", "ISG1", NULL, sh->isgn);
    sh->nosgn = read_sig(blob, size, "OSGN", "OSG1", "OSG5", sh->osgn);
    for (int i = 0; i < DXBC_MAX_REGS; i++) { t->in_reg[i] = t->out_reg[i] = -1; sh->out[i] = -1; }
    for (int i = 0; i < 8; i++) { t->color_reg[i] = -1; sh->color_reg[i] = -1; }
    t->depth_reg = -1; sh->depth_reg = -1; sh->pos_reg = -1;
    memset(t->res_target, 0xFF, sizeof t->res_target);
    irb_init(&t->b);
    int ok = !t->failed && translate(t);
    if (ok) {
        if (sh->type == DXBC_VERTEX) {
            for (int i = 0; i < DXBC_MAX_REGS; i++) sh->out[i] = (s16)t->out_reg[i];
            if (sh->pos_reg < 0) for (int i = 0; i < sh->nosgn; i++) if (sh->osgn[i].sysval == NAME_POSITION && sh->osgn[i].reg < DXBC_MAX_REGS) sh->pos_reg = t->out_reg[sh->osgn[i].reg];
            if (sh->pos_reg < 0) { fail(t, "the vertex shader does not write SV_Position"); ok = 0; }
        } else {
            for (int i = 0; i < 8; i++) sh->color_reg[i] = t->color_reg[i];
            sh->depth_reg = t->depth_reg;
        }
    }
    if (ok) irb_finish(&t->b, &sh->ir); else irb_free(&t->b);
    free(t);
    return ok;
}

void dxbc_free(dxbc_shader *s) { ir_free(&s->ir); }
