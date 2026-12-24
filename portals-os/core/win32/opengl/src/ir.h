/*
 * ir.h - the shader IR of Portals GL: what the GLSL compiler (glsl.c)
 * produces and what a backend consumes. The software backend interprets it
 * (sw_exec.c); a GPU backend would translate it (to Gen EU code, TGSI/NIR
 * for virgl, ...), see ../README.md "The driver interface".
 *
 * Model: a vector register machine in the style of ARB programs. Every
 * register holds four float components. Each instruction writes the
 * components in `wmask` of `dst`; component c of source i is component
 * SWZ(swz[i], c) of register src[i] (negated / absolute per `mod`).
 * Integers and booleans are kept as floats (exact up to 2^24; booleans are
 * 0.0 / 1.0). Function calls are inlined; control flow is structured
 * (IF/ELSE/ENDIF, LOOP/ENDLOOP, BRK, CONT, RET in an inlined FUNC, KILL)
 * so a SIMD backend can run it with per-lane masks.
 *
 * Register file of a stage: [0, nin) inputs, then the registers the backend
 * fills once per draw (uniform slots `ubc` and constants `consts`), then
 * temporaries and outputs. Uniform storage is an array of vec4 slots shared
 * by both stages of a program (glsl.h: pgl_uniform).
 */
#ifndef PGL_IR_H
#define PGL_IR_H

#include "pgl.h"

enum ir_op {
    IR_NOP,
    /* arithmetic, per component */
    IR_MOV, IR_ADD, IR_MUL, IR_DIV, IR_MAD, IR_MIN, IR_MAX, IR_FLOOR, IR_CEIL, IR_FRACT, IR_TRUNC,
    IR_ROUND, IR_ROUNDEVEN, IR_SIGN, IR_MOD, IR_RCP, IR_RSQ, IR_SQRT, IR_EXP2, IR_LOG2, IR_POW,
    IR_EXP, IR_LOG, IR_SIN, IR_COS, IR_TAN, IR_ASIN, IR_ACOS, IR_ATAN, IR_ATAN2, IR_LRP /* s0*s1 + (1-s0)*s2 */,
    IR_CLAMP /* min(max(s0,s1),s2) */, IR_STEP /* s1 >= s0 */, IR_SSTEP /* smoothstep(s0,s1,s2) */,
    IR_IDIV /* trunc(s0/s1) */, IR_IMOD /* s0 - s1*trunc(s0/s1) */,
    IR_BAND, IR_BOR, IR_BXOR, IR_BNOT, IR_SHL, IR_SHR,     /* on int32 values */
    /* comparisons -> 1.0 / 0.0 */
    IR_SLT, IR_SLE, IR_SGT, IR_SGE, IR_SEQ, IR_SNE,
    IR_AND, IR_OR, IR_XOR, IR_NOT,                          /* booleans */
    IR_SEL,                                                 /* s0 != 0 ? s1 : s2 */
    IR_ISNAN, IR_ISINF,
    /* reductions: result broadcast to every component of wmask */
    IR_DP2, IR_DP3, IR_DP4, IR_ANY2, IR_ANY3, IR_ANY4, IR_ALL2, IR_ALL3, IR_ALL4,
    IR_EQ2, IR_EQ3, IR_EQ4,                                 /* all components equal (vector ==) */
    /* square matrices in imm consecutive registers (columns): dst[0..imm) = inverse(s0[0..imm)); dst.x = det */
    IR_MATINV, IR_MATDET,
    /* derivatives (fragment stage: within each 2x2 quad) */
    IR_DDX, IR_DDY,
    /* indexing: imm = base register / uniform slot, imm2 = element count, imm3 = stride (registers) */
    IR_LDA,   /* dst = R[imm + clamp(trunc(s0.x)) * stride]      (per lane) */
    IR_STA,   /* R[imm + clamp(trunc(s0.x)) * stride] = s1         (per lane, masked) */
    IR_LDU,   /* dst = uniform slot [imm + clamp(trunc(s0.x)) * stride] */
    /* texturing: imm = uniform slot of the sampler (its .x is the unit), imm2 = PGL_TEX_* */
    IR_TEX,   /* s0 = coordinate; implicit lod in fragment shaders, lod 0 in vertex shaders */
    IR_TXB,   /* + s1.x bias */
    IR_TXL,   /* s1.x = lod */
    IR_TXD,   /* s1 = dPdx, s2 = dPdy */
    IR_TXF,   /* texelFetch: s0 = integer coordinate, s1.x = lod */
    IR_TXS,   /* textureSize: s0.x = lod */
    /* raw 32-bit patterns kept in the float registers - the integers and comparison masks of Direct3D 10+
     * byte code (dxbc_ir.c); per component, like the arithmetic above. MOD_NEG / MOD_ABS stay float
     * modifiers: do not use them on integer operands */
    IR_IADD, IR_ISUB, IR_IMUL, IR_INEG, IR_IMIN, IR_IMAX, IR_UMIN, IR_UMAX,
    IR_IAND, IR_IOR, IR_IXOR, IR_INOT, IR_ISHL, IR_ISHR, IR_USHR,           /* shift counts: s1 & 31 */
    IR_ILT, IR_IGE, IR_IEQ, IR_INE, IR_ULT, IR_UGE,                         /* -> 0xFFFFFFFF / 0 */
    IR_FLT, IR_FGE, IR_FEQ, IR_FNE,                                         /* float comparisons -> 0xFFFFFFFF / 0 */
    IR_ITOF, IR_UTOF, IR_FTOI, IR_FTOU,                                     /* int <-> float values */
    IR_MOVC,                                                                /* s0 bits != 0 ? s1 : s2 */
    /* control flow (imm = index of the matching instruction) */
    IR_IF,    /* s0.x != 0 */
    IR_ELSE, IR_ENDIF,
    IR_LOOP, IR_ENDLOOP,       /* LOOP.imm -> ENDLOOP, ENDLOOP.imm -> LOOP */
    IR_BRK,                    /* active lanes leave the innermost loop */
    IR_BRKIF,                  /* lanes with s0.x == 0 leave the innermost loop (loop conditions) */
    IR_CONT,
    IR_CONTJOIN,               /* end of a loop body: lanes that continued are active again (before the step) */
    IR_FUNC, IR_ENDFUNC, IR_RET,   /* inlined function body: RET leaves it */
    IR_KILL,                   /* discard the active lanes */
    IR_KILLIF,                 /* discard lanes with s0.x != 0 */
    IR_COUNT
};

/* texture targets of samplers */
enum { PGL_TEX_1D, PGL_TEX_2D, PGL_TEX_3D, PGL_TEX_CUBE, PGL_TEX_RECT, PGL_TEX_2D_ARRAY, PGL_TEX_TARGETS };
#define PGL_TEX_SHADOW 0x10        /* or'ed into imm2: compare with s0.z (s0.w for cube) */
#define PGL_TEX_PROJ   0x20        /* divide the coordinate by its last component */
#define PGL_TEX_OFFSET 0x40        /* not used yet */
#define PGL_TEX_INTCOORD 0x80      /* TXF / TXS: the coordinate and the lod are raw integers (Direct3D Load), the size is returned as integers */

#define SWZ(s, c) (((s) >> ((c) * 2)) & 3)
#define SWZ_XYZW 0xE4
#define SWZ_XXXX 0x00
#define MOD_NEG(i) (1u << (i))
#define MOD_ABS(i) (0x10u << (i))
#define MOD_SAT 0x80u              /* clamp the result to [0, 1] */

typedef struct ir_inst {
    u8  op, wmask, mod, pad;
    u16 dst, src[3];
    u8  swz[3], line_lo;
    s32 imm, imm2, imm3;
} ir_inst;

typedef struct { u16 reg, slot; } ir_ubc;            /* reg <- uniform slot */
typedef struct { u16 reg; float v[4]; } ir_const;

typedef struct ir_prog {
    ir_inst *code;
    int ncode, nregs, nin;
    ir_ubc *ubc;   int nubc;
    ir_const *consts; int nconsts;
    int uses_kill, uses_ddx, writes_depth, uses_tex;
    int max_loop_depth;
} ir_prog;

const char *ir_op_name(int op);
void ir_dump(const ir_prog *p, void (*out)(const char *line, void *ctx), void *ctx);
void ir_free(ir_prog *p);

#endif
