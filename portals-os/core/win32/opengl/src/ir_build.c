/* ir_build.c - IR and program construction without the GLSL compiler (ir_build.h). */
#include "ir_build.h"

void irb_init(irb *b) { memset(b, 0, sizeof *b); }
void irb_free(irb *b) { free(b->code); free(b->consts); free(b->ubc); memset(b, 0, sizeof *b); }
int irb_reg(irb *b, int n) { int r = b->nregs; b->nregs += n; return r; }

int irb_const_bits(irb *b, const u32 v[4])
{
    for (int i = 0; i < b->nconsts; i++) if (!memcmp(b->consts[i].v, v, 16)) return b->consts[i].reg;
    if (b->nconsts == b->ccap) { b->ccap = b->ccap ? b->ccap * 2 : 32; b->consts = realloc(b->consts, sizeof(ir_const) * (size_t)b->ccap); }
    ir_const *c = &b->consts[b->nconsts++];
    c->reg = (u16)irb_reg(b, 1);
    memcpy(c->v, v, 16);
    return c->reg;
}
int irb_const(irb *b, float x, float y, float z, float w)
{
    float f[4] = { x, y, z, w };
    u32 v[4];
    memcpy(v, f, 16);
    return irb_const_bits(b, v);
}
int irb_uniform(irb *b, int slot)
{
    for (int i = 0; i < b->nubc; i++) if (b->ubc[i].slot == slot) return b->ubc[i].reg;
    if (b->nubc == b->ucap) { b->ucap = b->ucap ? b->ucap * 2 : 32; b->ubc = realloc(b->ubc, sizeof(ir_ubc) * (size_t)b->ucap); }
    ir_ubc *u = &b->ubc[b->nubc++];
    u->reg = (u16)irb_reg(b, 1); u->slot = (u16)slot;
    return u->reg;
}
ir_inst *irb_emit(irb *b, int op)
{
    if (b->n == b->cap) { b->cap = b->cap ? b->cap * 2 : 128; b->code = realloc(b->code, sizeof(ir_inst) * (size_t)b->cap); }
    ir_inst *q = &b->code[b->n++];
    memset(q, 0, sizeof *q);
    q->op = (u8)op;
    q->swz[0] = q->swz[1] = q->swz[2] = SWZ_XYZW;
    if (op == IR_KILL || op == IR_KILLIF) b->uses_kill = 1;
    if (op == IR_DDX || op == IR_DDY) b->uses_ddx = 1;
    if (op >= IR_TEX && op <= IR_TXS) b->uses_tex = 1;
    if (op == IR_IF || op == IR_LOOP || op == IR_FUNC) { if (++b->depth > b->maxdepth) b->maxdepth = b->depth; }
    if (op == IR_ENDIF || op == IR_ENDLOOP || op == IR_ENDFUNC) b->depth--;
    return q;
}
ir_inst *irb_op(irb *b, int op, int dst, int wmask, int s0, int z0, int s1, int z1, int s2, int z2)
{
    ir_inst *q = irb_emit(b, op);
    q->dst = (u16)dst; q->wmask = (u8)wmask;
    q->src[0] = (u16)(s0 < 0 ? 0 : s0); q->swz[0] = (u8)z0;
    q->src[1] = (u16)(s1 < 0 ? 0 : s1); q->swz[1] = (u8)z1;
    q->src[2] = (u16)(s2 < 0 ? 0 : s2); q->swz[2] = (u8)z2;
    return q;
}
void irb_finish(irb *b, ir_prog *out)
{
    memset(out, 0, sizeof *out);
    out->code = b->code; out->ncode = b->n;
    out->nregs = b->nregs + 1;
    out->ubc = b->ubc; out->nubc = b->nubc;
    out->consts = b->consts; out->nconsts = b->nconsts;
    out->uses_kill = b->uses_kill; out->uses_ddx = b->uses_ddx; out->writes_depth = b->writes_depth; out->uses_tex = b->uses_tex;
    out->max_loop_depth = b->maxdepth;
    if (!out->code) out->code = pgl_zalloc(sizeof(ir_inst));
    memset(b, 0, sizeof *b);
}

void ir_clone(ir_prog *dst, const ir_prog *src, int off)
{
    *dst = *src;
    dst->code = malloc(sizeof(ir_inst) * (size_t)(src->ncode + 1));
    memcpy(dst->code, src->code, sizeof(ir_inst) * (size_t)src->ncode);
    dst->ubc = malloc(sizeof(ir_ubc) * (size_t)(src->nubc + 1));
    if (src->nubc) memcpy(dst->ubc, src->ubc, sizeof(ir_ubc) * (size_t)src->nubc);
    dst->consts = malloc(sizeof(ir_const) * (size_t)(src->nconsts + 1));
    if (src->nconsts) memcpy(dst->consts, src->consts, sizeof(ir_const) * (size_t)src->nconsts);
    if (!off) return;
    for (int i = 0; i < dst->nubc; i++) dst->ubc[i].slot = (u16)(dst->ubc[i].slot + off);
    for (int i = 0; i < dst->ncode; i++) {
        ir_inst *q = &dst->code[i];
        if (q->op == IR_LDU || (q->op >= IR_TEX && q->op <= IR_TXS)) q->imm += off;
    }
}

glsl_program *pgl_program_new(void)
{
    glsl_program *p = pgl_zalloc(sizeof *p);
    p->pos_reg = p->psize_reg = p->clipdist_reg = p->clipvertex_reg = p->depth_reg = -1;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) p->color_reg[i] = -1;
    for (int i = 0; i < PGL_MAX_VARYING; i++) { p->vary[i].reg = -1; p->vary[i].back = -1; p->vary[i].ncomp = 4; }
    return p;
}
