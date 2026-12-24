/*
 * ir_build.h - building shader IR (ir.h) and linked programs (glsl.h:
 * glsl_program) without the GLSL compiler: what the Direct3D byte-code
 * translators (win32/d3d9/sm3_ir.c, win32/d3d11/dxbc_ir.c) and the Direct3D
 * front ends use to hand a backend the same objects the GL front end does.
 */
#ifndef PGL_IR_BUILD_H
#define PGL_IR_BUILD_H

#include "glsl.h"

typedef struct irb {
    ir_inst *code; int n, cap;
    ir_const *consts; int nconsts, ccap;
    ir_ubc *ubc; int nubc, ucap;
    int nregs;
    int uses_kill, uses_ddx, writes_depth, uses_tex;
    int depth, maxdepth;
} irb;

void irb_init(irb *b);
void irb_free(irb *b);                                   /* drops everything not handed to irb_finish() */
int  irb_reg(irb *b, int n);                             /* n new registers; returns the first */
int  irb_const(irb *b, float x, float y, float z, float w);   /* a register holding a constant (shared) */
int  irb_const_bits(irb *b, const u32 v[4]);             /* the same from raw bit patterns (integers) */
int  irb_uniform(irb *b, int slot);                      /* a register loaded from a uniform slot per draw (shared) */
ir_inst *irb_emit(irb *b, int op);                       /* swizzles preset to xyzw */
ir_inst *irb_op(irb *b, int op, int dst, int wmask, int s0, int z0, int s1, int z1, int s2, int z2);
void irb_finish(irb *b, ir_prog *out);                   /* out owns the code; b is empty afterwards */

/* a copy of an IR program with every uniform slot moved by slot_offset */
void ir_clone(ir_prog *dst, const ir_prog *src, int slot_offset);

/* an empty linked program (registers "not written"); free with glsl_program_free() */
glsl_program *pgl_program_new(void);

#endif
