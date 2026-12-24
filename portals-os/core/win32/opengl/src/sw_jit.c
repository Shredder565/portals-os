/*
 * sw_jit.c - the x86-64 JIT of the software backend: shader IR (ir.h) to
 * machine code, SSE2 (4 lanes per instruction, the baseline of x86-64) or
 * AVX2 (8 lanes) when CPUID and the OS allow it.
 *
 * It compiles exactly what the interpreter (sw_exec.c) does, which stays
 * the reference and the fallback: the same registers (sw_reg, structures
 * of arrays, 16 lanes), the same per-lane masks for control flow, the same
 * floating-point operations in the same order (no FMA, no rsqrt/rcp
 * approximations, no SSE4 rounding), so results are bit-identical and
 * tests/opengl/conf/jittest.c compares the two on every shader it can find.
 *
 *   - The frequent data instructions are compiled in line: per written
 *     component, per chunk of 4 / 8 lanes: load the sources through their
 *     swizzles, apply abs / negate, the operation, saturate, store - or
 *     blend with the old value through the execution mask inside control
 *     flow. No register allocation: an IR register lives in memory, which
 *     keeps the code a drop-in for sw_ir_exec() (inputs, uniforms and
 *     outputs are where the rasteriser expects them).
 *   - Everything else (transcendental functions, texturing, indexed
 *     loads, matrix inverse, derivatives) calls sw_ir_exec_inst(), the
 *     interpreter's own code for one instruction.
 *   - Control flow is structured, so the interpreter's frame stack becomes
 *     fixed slots in a stack frame (entry mask, break/condition mask, loop
 *     counter per nesting level) and its jumps become real jumps.
 *
 * Calling convention of the generated function: fn(R, env, frame, consts);
 * rbx = R, rbp = env, r14 = frame, r15 = constants; xmm0-5 are scratch
 * (volatile in both the System V and the Windows x64 ABI).
 */
#include "sw.h"

#if defined(__x86_64__) || defined(_M_X64)

#include <stdio.h>

#define L SW_LANES

/* ---- the frame: masks and temporaries, 64-byte aligned ---- */
#define F_EXEC   0
#define F_LANES  64
#define F_TMP    128                 /* float[4][16] */
#define F_FRAMES 384
#define FR_SIZE  192
#define FR_ENTRY 0
#define FR_A     64
#define FR_ITERS 128
#define MAX_DEPTH 24

/* ---- constants (r15) ---- */
typedef struct { u32 v[8]; } __attribute__((aligned(32))) cvec;
enum { K_ZERO, K_ONE, K_ABS, K_SIGN, K_2P23, K_HALF, K_TWO, K_THREE, K_COUNT };
static const cvec jit_consts[K_COUNT] = {
#define REP(x) { { x, x, x, x, x, x, x, x } }
    REP(0u), REP(0x3F800000u), REP(0x7FFFFFFFu), REP(0x80000000u), REP(0x4B000000u), REP(0x3F000000u), REP(0x40000000u), REP(0x40400000u),
#undef REP
};

struct sw_jit {
    void (*fn)(sw_reg *R, sw_ir_env *env, void *frame, const void *consts);
    void *mem; size_t memsize, codesize;
    int frame_size, avx2;
    int inline_insts, call_insts;
};

/* ---- emitter ---- */
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
#define B_R   RBX
#define B_ENV RBP
#define B_F   R14
#define B_K   R15

typedef struct { int isreg, reg, base; s32 disp; } opnd;
static inline opnd XR(int r) { opnd o = { 1, r, 0, 0 }; return o; }
static inline opnd MEM(int base, s32 disp) { opnd o = { 0, 0, base, disp }; return o; }

typedef struct { int pos; int target; } fixup;
typedef struct {
    u8 *buf; size_t n, cap;
    int avx, W, nchunk;
    int *label;                      /* code offset of IR instruction i, -1 */
    fixup *fix; int nfix, fixcap;
    int fail;
} E;

static void eb(E *e, int b) { if (e->n < e->cap) e->buf[e->n] = (u8)b; else e->fail = 1; e->n++; }
static void e32(E *e, u32 v) { eb(e, v & 255); eb(e, (v >> 8) & 255); eb(e, (v >> 16) & 255); eb(e, v >> 24); }
static void e64(E *e, u64 v) { e32(e, (u32)v); e32(e, (u32)(v >> 32)); }
static void modrm(E *e, int reg, opnd rm)
{
    if (rm.isreg) { eb(e, 0xC0 | ((reg & 7) << 3) | (rm.reg & 7)); return; }
    if (rm.disp >= -128 && rm.disp <= 127) { eb(e, 0x40 | ((reg & 7) << 3) | (rm.base & 7)); eb(e, rm.disp & 255); }
    else { eb(e, 0x80 | ((reg & 7) << 3) | (rm.base & 7)); e32(e, (u32)rm.disp); }
}
/* a vector instruction of the 0F map: reg <- reg op rm (two-operand SSE form; with VEX the first source is reg
 * again unless nds == 0: instructions without a first source). pp: 0 none, 1 66, 2 F3, 3 F2 */
static void vop_full(E *e, int pp, int opc, int reg, opnd rm, int nds, int imm)
{
    int bext = rm.isreg ? (rm.reg >> 3) & 1 : (rm.base >> 3) & 1;
    if (e->avx) {
        int vvvv = nds ? (~reg & 15) : 15;
        if (!bext) { eb(e, 0xC5); eb(e, 0x80 | (vvvv << 3) | 0x04 | pp); }
        else { eb(e, 0xC4); eb(e, 0xC0 | 0x01); eb(e, (vvvv << 3) | 0x04 | pp); }        /* R=1 X=1 B=0 (inverted), map 0F */
    } else {
        if (pp == 1) eb(e, 0x66); else if (pp == 2) eb(e, 0xF3); else if (pp == 3) eb(e, 0xF2);
        if (bext) eb(e, 0x41);
        eb(e, 0x0F);
    }
    eb(e, opc);
    modrm(e, reg, rm);
    if (imm >= 0) eb(e, imm);
}
#define vop(e, pp, opc, reg, rm) vop_full(e, pp, opc, reg, rm, 1, -1)
#define vop2(e, pp, opc, reg, rm) vop_full(e, pp, opc, reg, rm, 0, -1)
static void v_load(E *e, int x, opnd m) { vop2(e, 0, 0x28, x, m); }            /* movaps x, m */
static void v_store(E *e, opnd m, int x) { vop2(e, 0, 0x29, x, m); }           /* movaps m, x */
static void v_mov(E *e, int d, int s) { if (d != s) vop2(e, 0, 0x28, d, XR(s)); }
#define v_add(e, d, s)   vop(e, 0, 0x58, d, s)
#define v_mul(e, d, s)   vop(e, 0, 0x59, d, s)
#define v_sub(e, d, s)   vop(e, 0, 0x5C, d, s)
#define v_div(e, d, s)   vop(e, 0, 0x5E, d, s)
#define v_min(e, d, s)   vop(e, 0, 0x5D, d, s)
#define v_max(e, d, s)   vop(e, 0, 0x5F, d, s)
#define v_and(e, d, s)   vop(e, 0, 0x54, d, s)
#define v_andn(e, d, s)  vop(e, 0, 0x55, d, s)      /* d = ~d & s */
#define v_or(e, d, s)    vop(e, 0, 0x56, d, s)
#define v_xor(e, d, s)   vop(e, 0, 0x57, d, s)
#define v_sqrt(e, d, s)  vop2(e, 0, 0x51, d, s)
#define v_cmp(e, d, s, pred) vop_full(e, 0, 0xC2, d, s, 1, pred)   /* 0 eq 1 lt 2 le 4 neq */
#define v_cvtt(e, d, s)  vop2(e, 2, 0x5B, d, s)     /* cvttps2dq */
#define v_cvti(e, d, s)  vop2(e, 0, 0x5B, d, s)     /* cvtdq2ps */
#define v_pand(e, d, s)  vop(e, 1, 0xDB, d, s)
#define v_por(e, d, s)   vop(e, 1, 0xEB, d, s)
#define v_pxor(e, d, s)  vop(e, 1, 0xEF, d, s)
#define v_pcmpeqd(e, d, s) vop(e, 1, 0x76, d, s)
static void v_movmsk(E *e, int gpr, int x) { vop2(e, 0, 0x50, gpr, XR(x)); }
static opnd KC(int k) { return MEM(B_K, k * 32); }

static void g_mov_rr(E *e, int d, int s) { eb(e, 0x48 | ((s >> 3) << 2) | (d >> 3)); eb(e, 0x89); eb(e, 0xC0 | ((s & 7) << 3) | (d & 7)); }
static void g_mov_imm64(E *e, int d, u64 v) { eb(e, 0x48 | (d >> 3)); eb(e, 0xB8 | (d & 7)); e64(e, v); }
static void g_xor32(E *e, int r) { if (r >= 8) eb(e, 0x45); eb(e, 0x31); eb(e, 0xC0 | ((r & 7) << 3) | (r & 7)); }
static void g_push(E *e, int r) { if (r >= 8) eb(e, 0x41); eb(e, 0x50 | (r & 7)); }
static void g_pop(E *e, int r) { if (r >= 8) eb(e, 0x41); eb(e, 0x58 | (r & 7)); }
static void g_vzeroupper(E *e) { if (e->avx) { eb(e, 0xC5); eb(e, 0xF8); eb(e, 0x77); } }
/* jumps: returns the position of the rel32 for a local patch, or records a fixup to an IR label */
static int g_jcc(E *e, int cc) { eb(e, 0x0F); eb(e, 0x80 | cc); e32(e, 0); return (int)e->n - 4; }
static int g_jmp(E *e) { eb(e, 0xE9); e32(e, 0); return (int)e->n - 4; }
static void patch_here(E *e, int pos) { if (e->fail) return; s32 rel = (s32)((int)e->n - (pos + 4)); memcpy(e->buf + pos, &rel, 4); }
static void fix_to(E *e, int pos, int target)
{
    if (e->nfix == e->fixcap) { e->fixcap = e->fixcap ? e->fixcap * 2 : 64; e->fix = realloc(e->fix, sizeof(fixup) * (size_t)e->fixcap); }
    e->fix[e->nfix].pos = pos; e->fix[e->nfix].target = target; e->nfix++;
}
#define CC_Z 4
#define CC_NZ 5
#define CC_L 0xC

/* ---- operands of an IR instruction ---- */
static opnd rmem(int reg, int comp, int chunk, int W) { return MEM(B_R, (s32)(reg * (int)sizeof(sw_reg) + comp * 64 + chunk * W)); }
static opnd src_mem(const E *e, const ir_inst *q, int k, int c, int chunk) { return rmem(q->src[k], SWZ(q->swz[k], c), chunk, e->W); }
static int src_plain(const ir_inst *q, int k) { return !(q->mod & (MOD_NEG(k) | MOD_ABS(k))); }
static void load_src(E *e, int x, const ir_inst *q, int k, int c, int chunk)
{
    v_load(e, x, src_mem(e, q, k, c, chunk));
    if (q->mod & MOD_ABS(k)) v_and(e, x, KC(K_ABS));
    if (q->mod & MOD_NEG(k)) v_xor(e, x, KC(K_SIGN));
}
/* the source as an operand: memory when it needs no modifier, else loaded into scratch register x */
static opnd src_op(E *e, int x, const ir_inst *q, int k, int c, int chunk)
{
    if (src_plain(q, k)) return src_mem(e, q, k, c, chunk);
    load_src(e, x, q, k, c, chunk);
    return XR(x);
}

/* x = floor(x) / trunc(x) exactly as pgl_floor / pgl_trunc compute them; t1, t2 scratch */
static void emit_floor(E *e, int x, int t1, int t2, int trunc)
{
    v_cvtt(e, t1, XR(x)); v_cvti(e, t1, XR(t1));                 /* t = (float)(s32)x */
    if (!trunc) {
        v_mov(e, t2, x); v_cmp(e, t2, XR(t1), 1);                /* x < t */
        v_and(e, t2, KC(K_ONE)); v_sub(e, t1, XR(t2));           /* t - 1 */
    }
    v_mov(e, t2, x); v_and(e, t2, KC(K_ABS)); v_cmp(e, t2, KC(K_2P23), 1);   /* |x| < 2^23 */
    v_and(e, t1, XR(t2)); v_andn(e, t2, XR(x)); v_or(e, t1, XR(t2));
    v_mov(e, x, t1);
}

/* which sources an in-line opcode reads; 0 = not compiled in line */
static int inline_nsrc(int op)
{
    switch (op) {
    case IR_MOV: case IR_FLOOR: case IR_CEIL: case IR_FRACT: case IR_TRUNC: case IR_ROUND: case IR_SIGN: case IR_RCP: case IR_RSQ: case IR_SQRT:
    case IR_INEG: case IR_INOT: case IR_ITOF: case IR_FTOI:
    case IR_NOT: case IR_ISNAN: case IR_BNOT: case IR_ANY2: case IR_ANY3: case IR_ANY4: case IR_ALL2: case IR_ALL3: case IR_ALL4:
        return 1;
    case IR_ADD: case IR_MUL: case IR_DIV: case IR_MIN: case IR_MAX: case IR_MOD: case IR_STEP: case IR_IDIV: case IR_IMOD:
    case IR_BAND: case IR_BOR: case IR_BXOR: case IR_SLT: case IR_SLE: case IR_SGT: case IR_SGE: case IR_SEQ: case IR_SNE:
    case IR_IADD: case IR_ISUB: case IR_IAND: case IR_IOR: case IR_IXOR: case IR_ILT: case IR_IGE: case IR_IEQ: case IR_INE:
    case IR_FLT: case IR_FGE: case IR_FEQ: case IR_FNE:
    case IR_AND: case IR_OR: case IR_XOR: case IR_DP2: case IR_DP3: case IR_DP4: case IR_EQ2: case IR_EQ3: case IR_EQ4:
        return 2;
    case IR_MAD: case IR_LRP: case IR_CLAMP: case IR_SSTEP: case IR_SEL: case IR_MOVC:
        return 3;
    }
    return 0;
}
static int is_reduction(int op) { return op >= IR_DP2 && op <= IR_EQ4; }

/* component c of an in-line instruction for one chunk: the result ends in xmm0 */
static void emit_comp(E *e, const ir_inst *q, int c, int ch)
{
    #define A(x) src_op(e, x, q, 0, c, ch)
    #define B(x) src_op(e, x, q, 1, c, ch)
    #define C(x) src_op(e, x, q, 2, c, ch)
    opnd o;
    switch (q->op) {
    case IR_MOV: load_src(e, 0, q, 0, c, ch); break;
    case IR_ADD: load_src(e, 0, q, 0, c, ch); o = B(1); v_add(e, 0, o); break;
    case IR_MUL: load_src(e, 0, q, 0, c, ch); o = B(1); v_mul(e, 0, o); break;
    case IR_DIV: load_src(e, 0, q, 0, c, ch); o = B(1); v_div(e, 0, o); break;
    case IR_MAD: load_src(e, 0, q, 0, c, ch); o = B(1); v_mul(e, 0, o); o = C(1); v_add(e, 0, o); break;
    case IR_MIN: load_src(e, 0, q, 1, c, ch); o = A(1); v_min(e, 0, o); break;       /* y < x ? y : x */
    case IR_MAX: load_src(e, 0, q, 1, c, ch); o = A(1); v_max(e, 0, o); break;       /* x < y ? y : x */
    case IR_FLOOR: load_src(e, 0, q, 0, c, ch); emit_floor(e, 0, 1, 2, 0); break;
    case IR_TRUNC: load_src(e, 0, q, 0, c, ch); emit_floor(e, 0, 1, 2, 1); break;
    case IR_CEIL: load_src(e, 0, q, 0, c, ch); v_xor(e, 0, KC(K_SIGN)); emit_floor(e, 0, 1, 2, 0); v_xor(e, 0, KC(K_SIGN)); break;
    case IR_FRACT: load_src(e, 3, q, 0, c, ch); v_mov(e, 0, 3); emit_floor(e, 3, 1, 2, 0); v_sub(e, 0, XR(3)); break;
    case IR_ROUND: load_src(e, 0, q, 0, c, ch); v_add(e, 0, KC(K_HALF)); emit_floor(e, 0, 1, 2, 0); break;
    case IR_SIGN:
        load_src(e, 2, q, 0, c, ch);
        v_load(e, 0, KC(K_ZERO)); v_cmp(e, 0, XR(2), 1); v_and(e, 0, KC(K_ONE));     /* 0 < x */
        v_cmp(e, 2, KC(K_ZERO), 1); v_and(e, 2, KC(K_ONE));                          /* x < 0 */
        v_sub(e, 0, XR(2));
        break;
    case IR_MOD: case IR_IDIV: case IR_IMOD:                                          /* x - y * floor(x / y) */
        load_src(e, 0, q, 0, c, ch); load_src(e, 4, q, 1, c, ch);
        v_mov(e, 3, 0); v_div(e, 3, XR(4));
        emit_floor(e, 3, 1, 2, q->op != IR_MOD);
        if (q->op == IR_IDIV) { v_mov(e, 0, 3); break; }
        v_mul(e, 3, XR(4)); v_sub(e, 0, XR(3));
        break;
    case IR_RCP: o = A(1); v_load(e, 0, KC(K_ONE)); v_div(e, 0, o); break;
    case IR_RSQ: o = A(1); v_sqrt(e, 1, o); v_load(e, 0, KC(K_ONE)); v_div(e, 0, XR(1)); break;
    case IR_SQRT: o = A(1); v_sqrt(e, 0, o); break;
    case IR_LRP:                                                                      /* z + x * (y - z) */
        load_src(e, 0, q, 1, c, ch); load_src(e, 2, q, 2, c, ch);
        v_sub(e, 0, XR(2)); o = A(1); v_mul(e, 0, o); v_add(e, 0, XR(2));
        break;
    case IR_CLAMP: load_src(e, 0, q, 0, c, ch); o = B(1); v_max(e, 0, o); o = C(1); v_min(e, 0, o); break;
    case IR_STEP: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 2); v_and(e, 0, KC(K_ONE)); break;      /* x <= y */
    case IR_SSTEP:
        load_src(e, 2, q, 0, c, ch);                                                  /* a */
        load_src(e, 0, q, 2, c, ch); v_sub(e, 0, XR(2));                              /* d - a */
        load_src(e, 1, q, 1, c, ch); v_sub(e, 1, XR(2));                              /* b - a */
        v_div(e, 0, XR(1)); v_max(e, 0, KC(K_ZERO)); v_min(e, 0, KC(K_ONE));          /* t */
        v_mov(e, 1, 0); v_mul(e, 1, XR(1));                                           /* t * t */
        v_load(e, 2, KC(K_TWO)); v_mul(e, 2, XR(0));
        v_load(e, 3, KC(K_THREE)); v_sub(e, 3, XR(2));
        v_mul(e, 1, XR(3)); v_mov(e, 0, 1);
        break;
    case IR_BAND: case IR_BOR: case IR_BXOR:
        o = A(0); v_cvtt(e, 0, o); o = B(1); v_cvtt(e, 1, o);
        if (q->op == IR_BAND) v_pand(e, 0, XR(1)); else if (q->op == IR_BOR) v_por(e, 0, XR(1)); else v_pxor(e, 0, XR(1));
        v_cvti(e, 0, XR(0));
        break;
    case IR_BNOT: o = A(0); v_cvtt(e, 0, o); v_pcmpeqd(e, 1, XR(1)); v_pxor(e, 0, XR(1)); v_cvti(e, 0, XR(0)); break;
    case IR_SLT: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 1); v_and(e, 0, KC(K_ONE)); break;
    case IR_SLE: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 2); v_and(e, 0, KC(K_ONE)); break;
    case IR_SGT: load_src(e, 0, q, 1, c, ch); o = A(1); v_cmp(e, 0, o, 1); v_and(e, 0, KC(K_ONE)); break;
    case IR_SGE: load_src(e, 0, q, 1, c, ch); o = A(1); v_cmp(e, 0, o, 2); v_and(e, 0, KC(K_ONE)); break;
    case IR_SEQ: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 0); v_and(e, 0, KC(K_ONE)); break;
    case IR_SNE: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 4); v_and(e, 0, KC(K_ONE)); break;
    case IR_AND: case IR_OR: case IR_XOR:
        load_src(e, 0, q, 0, c, ch); v_cmp(e, 0, KC(K_ZERO), 4);
        load_src(e, 1, q, 1, c, ch); v_cmp(e, 1, KC(K_ZERO), 4);
        if (q->op == IR_AND) v_and(e, 0, XR(1)); else if (q->op == IR_OR) v_or(e, 0, XR(1)); else v_xor(e, 0, XR(1));
        v_and(e, 0, KC(K_ONE));
        break;
    case IR_NOT: load_src(e, 0, q, 0, c, ch); v_cmp(e, 0, KC(K_ZERO), 0); v_and(e, 0, KC(K_ONE)); break;
    case IR_SEL:
        load_src(e, 0, q, 0, c, ch); v_cmp(e, 0, KC(K_ZERO), 4);
        load_src(e, 1, q, 1, c, ch); v_and(e, 1, XR(0));
        o = C(2); v_andn(e, 0, o); v_or(e, 0, XR(1));
        break;
    case IR_ISNAN: load_src(e, 0, q, 0, c, ch); v_cmp(e, 0, XR(0), 4); v_and(e, 0, KC(K_ONE)); break;
    /* raw integers and masks */
    case IR_IADD: load_src(e, 0, q, 0, c, ch); o = B(1); vop(e, 1, 0xFE, 0, o); break;                 /* paddd */
    case IR_ISUB: load_src(e, 0, q, 0, c, ch); o = B(1); vop(e, 1, 0xFA, 0, o); break;                 /* psubd */
    case IR_INEG: o = A(1); v_pxor(e, 0, XR(0)); vop(e, 1, 0xFA, 0, o); break;
    case IR_IAND: load_src(e, 0, q, 0, c, ch); o = B(1); v_pand(e, 0, o); break;
    case IR_IOR: load_src(e, 0, q, 0, c, ch); o = B(1); v_por(e, 0, o); break;
    case IR_IXOR: load_src(e, 0, q, 0, c, ch); o = B(1); v_pxor(e, 0, o); break;
    case IR_INOT: load_src(e, 0, q, 0, c, ch); v_pcmpeqd(e, 1, XR(1)); v_pxor(e, 0, XR(1)); break;
    case IR_ILT: load_src(e, 0, q, 1, c, ch); o = A(1); vop(e, 1, 0x66, 0, o); break;                  /* pcmpgtd: y > x */
    case IR_IGE: load_src(e, 0, q, 1, c, ch); o = A(1); vop(e, 1, 0x66, 0, o); v_pcmpeqd(e, 1, XR(1)); v_pxor(e, 0, XR(1)); break;
    case IR_IEQ: load_src(e, 0, q, 0, c, ch); o = B(1); v_pcmpeqd(e, 0, o); break;
    case IR_INE: load_src(e, 0, q, 0, c, ch); o = B(1); v_pcmpeqd(e, 0, o); v_pcmpeqd(e, 1, XR(1)); v_pxor(e, 0, XR(1)); break;
    case IR_FLT: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 1); break;
    case IR_FGE: load_src(e, 0, q, 1, c, ch); o = A(1); v_cmp(e, 0, o, 2); break;
    case IR_FEQ: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 0); break;
    case IR_FNE: load_src(e, 0, q, 0, c, ch); o = B(1); v_cmp(e, 0, o, 4); break;
    case IR_ITOF: o = A(0); v_cvti(e, 0, o); break;
    case IR_FTOI: o = A(0); v_cvtt(e, 0, o); break;
    case IR_MOVC:
        load_src(e, 0, q, 0, c, ch); v_pxor(e, 1, XR(1)); v_pcmpeqd(e, 0, XR(1));                     /* mask: s0 == 0 */
        load_src(e, 1, q, 2, c, ch); v_and(e, 1, XR(0));
        o = B(2); v_andn(e, 0, o); v_or(e, 0, XR(1));
        break;
    }
    #undef A
    #undef B
    #undef C
}

/* a reduction for one chunk: the result (the same for every written component) ends in xmm0 */
static void emit_reduce(E *e, const ir_inst *q, int ch)
{
    int op = q->op;
    if (op >= IR_DP2 && op <= IR_DP4) {
        int n = op - IR_DP2 + 2;
        v_load(e, 0, KC(K_ZERO));
        for (int k = 0; k < n; k++) { load_src(e, 1, q, 0, k, ch); opnd o = src_op(e, 2, q, 1, k, ch); v_mul(e, 1, o); v_add(e, 0, XR(1)); }
    } else if (op >= IR_ANY2 && op <= IR_ALL4) {
        int all = op >= IR_ALL2, n = all ? op - IR_ALL2 + 2 : op - IR_ANY2 + 2;
        for (int k = 0; k < n; k++) {
            load_src(e, k ? 1 : 0, q, 0, k, ch); v_cmp(e, k ? 1 : 0, KC(K_ZERO), 4);
            if (k) { if (all) v_and(e, 0, XR(1)); else v_or(e, 0, XR(1)); }
        }
        v_and(e, 0, KC(K_ONE));
    } else {
        int n = op - IR_EQ2 + 2;
        for (int k = 0; k < n; k++) {
            load_src(e, k ? 1 : 0, q, 0, k, ch); opnd o = src_op(e, 2, q, 1, k, ch); v_cmp(e, k ? 1 : 0, o, 0);
            if (k) v_and(e, 0, XR(1));
        }
        v_and(e, 0, KC(K_ONE));
    }
}

/* xmm0 -> destination (blended through the execution mask when `partial`) */
static void emit_store(E *e, opnd dst, int ch, int partial, int sat)
{
    if (sat) { v_max(e, 0, KC(K_ZERO)); v_min(e, 0, KC(K_ONE)); }
    if (partial) {
        v_load(e, 5, MEM(B_F, F_EXEC + ch * e->W));
        v_and(e, 0, XR(5)); v_andn(e, 5, dst); v_or(e, 0, XR(5));
    }
    v_store(e, dst, 0);
}

static void emit_call_inst(E *e, const ir_inst *q, int partial)
{
#ifdef _WIN32
    static const int arg[4] = { RCX, RDX, R8, R9 };
#else
    static const int arg[4] = { RDI, RSI, RDX, RCX };
#endif
    g_vzeroupper(e);
    g_mov_imm64(e, arg[0], (u64)(uintptr_t)q);
    g_mov_rr(e, arg[1], B_R);
    g_mov_rr(e, arg[2], B_ENV);
    if (partial) g_mov_rr(e, arg[3], B_F); else g_xor32(e, arg[3]);
    g_mov_imm64(e, RAX, (u64)(uintptr_t)sw_ir_exec_inst);
    eb(e, 0xFF); eb(e, 0xD0);                                    /* call rax */
}

static void emit_data(E *e, const ir_inst *q, int partial, sw_jit *j)
{
    int op = q->op, wm = q->wmask & 15;
    if (op == IR_NOP) return;
    int ns = inline_nsrc(op);
    if (!ns) { emit_call_inst(e, q, partial); j->call_insts++; return; }
    if (!wm) return;
    j->inline_insts++;
    int sat = (q->mod & MOD_SAT) != 0;
    if (is_reduction(op)) {
        for (int ch = 0; ch < e->nchunk; ch++) {
            emit_reduce(e, q, ch);
            if (sat) { v_max(e, 0, KC(K_ZERO)); v_min(e, 0, KC(K_ONE)); }
            if (partial) v_load(e, 5, MEM(B_F, F_EXEC + ch * e->W));
            for (int c = 0; c < 4; c++) if (wm & (1 << c)) {
                opnd d = rmem(q->dst, c, ch, e->W);
                if (partial) { v_mov(e, 1, 0); v_and(e, 1, XR(5)); v_mov(e, 2, 5); v_andn(e, 2, d); v_or(e, 1, XR(2)); v_store(e, d, 1); }
                else v_store(e, d, 0);
            }
        }
        return;
    }
    /* a component written before a later component reads it through a swizzle: go through the temporaries */
    int hazard = 0;
    for (int c2 = 0; c2 < 4; c2++) if (wm & (1 << c2))
        for (int k = 0; k < ns; k++) if (q->src[k] == q->dst) { int rd = SWZ(q->swz[k], c2); if (rd < c2 && (wm & (1 << rd))) hazard = 1; }
    for (int c = 0; c < 4; c++) if (wm & (1 << c))
        for (int ch = 0; ch < e->nchunk; ch++) {
            emit_comp(e, q, c, ch);
            if (hazard) { if (sat) { v_max(e, 0, KC(K_ZERO)); v_min(e, 0, KC(K_ONE)); } v_store(e, MEM(B_F, F_TMP + c * 64 + ch * e->W), 0); }
            else emit_store(e, rmem(q->dst, c, ch, e->W), ch, partial, sat);
        }
    if (hazard)
        for (int c = 0; c < 4; c++) if (wm & (1 << c))
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, 0, MEM(B_F, F_TMP + c * 64 + ch * e->W)); emit_store(e, rmem(q->dst, c, ch, e->W), ch, partial, 0); }
}

/* ---- control flow ---- */
typedef struct { int kind, endpc, loop_inst, partial_outer; } cframe;

static opnd fexec(E *e, int ch) { return MEM(B_F, F_EXEC + ch * e->W); }
static opnd flanes(E *e, int ch) { return MEM(B_F, F_LANES + ch * e->W); }
static opnd fr(E *e, int depth, int field, int ch) { return MEM(B_F, F_FRAMES + depth * FR_SIZE + field + ch * e->W); }
static void test_any(E *e, int x) { v_movmsk(e, RAX, x); eb(e, 0x85); eb(e, 0xC0); }     /* test eax, eax */
static void jump_ir(E *e, int cc, int target) { int pos = cc < 0 ? g_jmp(e) : g_jcc(e, cc); fix_to(e, pos, target); }
static void cond_mask(E *e, int x, const ir_inst *q, int ch, int pred)
{
    v_load(e, x, rmem(q->src[0], SWZ(q->swz[0], 0), ch, e->W));
    v_cmp(e, x, KC(K_ZERO), pred);
}

sw_jit *sw_jit_compile(const ir_prog *p, int avx2)
{
    if (!p || p->ncode <= 0) return NULL;
    sw_jit *j = pgl_zalloc(sizeof *j);
    E em, *e = &em;
    memset(e, 0, sizeof *e);
    e->avx = avx2 != 0; e->W = avx2 ? 32 : 16; e->nchunk = 64 / e->W;
    e->cap = (size_t)p->ncode * 4096 + 4096;
    e->buf = malloc(e->cap);
    e->label = malloc(sizeof(int) * (size_t)(p->ncode + 2));
    for (int i = 0; i <= p->ncode + 1; i++) e->label[i] = -1;
    cframe fs[MAX_DEPTH];
    int sp = 0, maxsp = 0, partial = 0, ok = 1;
    const int END = p->ncode;

    /* prologue */
    g_push(e, RBX); g_push(e, RBP); g_push(e, R14); g_push(e, R15);
    eb(e, 0x48); eb(e, 0x83); eb(e, 0xEC); eb(e, 40);            /* sub rsp, 40: shadow space, 16-byte alignment */
#ifdef _WIN32
    g_mov_rr(e, B_R, RCX); g_mov_rr(e, B_ENV, RDX); g_mov_rr(e, B_F, R8); g_mov_rr(e, B_K, R9);
#else
    g_mov_rr(e, B_R, RDI); g_mov_rr(e, B_ENV, RSI); g_mov_rr(e, B_F, RDX); g_mov_rr(e, B_K, RCX);
#endif
    const s32 kill_off = (s32)offsetof(sw_ir_env, kill);

    for (int pc = 0; pc < p->ncode && ok; pc++) {
        const ir_inst *q = &p->code[pc];
        int op = q->op;
        e->label[pc] = (int)e->n;
        if (op < IR_IF) { emit_data(e, q, partial, j); continue; }
        switch (op) {
        case IR_IF:
            if (sp >= MAX_DEPTH) { ok = 0; break; }
            for (int ch = 0; ch < e->nchunk; ch++) {
                v_load(e, 0, fexec(e, ch)); v_store(e, fr(e, sp, FR_ENTRY, ch), 0);
                cond_mask(e, 1, q, ch, 4); v_and(e, 1, XR(0));
                v_store(e, fr(e, sp, FR_A, ch), 1); v_store(e, fexec(e, ch), 1);
                if (ch) v_or(e, 2, XR(1)); else v_mov(e, 2, 1);
            }
            test_any(e, 2); jump_ir(e, CC_Z, q->imm);
            fs[sp].kind = IR_IF; fs[sp].endpc = q->imm; fs[sp].partial_outer = partial; sp++;
            partial = 1;
            break;
        case IR_ELSE:
            if (sp < 1 || fs[sp - 1].kind != IR_IF) { ok = 0; break; }
            for (int ch = 0; ch < e->nchunk; ch++) {
                v_load(e, 1, fr(e, sp - 1, FR_A, ch)); v_andn(e, 1, fr(e, sp - 1, FR_ENTRY, ch)); v_store(e, fexec(e, ch), 1);
                if (ch) v_or(e, 2, XR(1)); else v_mov(e, 2, 1);
            }
            test_any(e, 2); jump_ir(e, CC_Z, q->imm);
            fs[sp - 1].endpc = q->imm;
            break;
        case IR_ENDIF: case IR_ENDFUNC:
            if (sp < 1 || fs[sp - 1].kind != (op == IR_ENDIF ? IR_IF : IR_FUNC)) { ok = 0; break; }
            sp--;
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, 0, fr(e, sp, FR_ENTRY, ch)); v_store(e, fexec(e, ch), 0); }
            partial = fs[sp].partial_outer;
            break;
        case IR_LOOP: {
            if (sp >= MAX_DEPTH) { ok = 0; break; }
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, ch ? 1 : 0, fexec(e, ch)); v_store(e, fr(e, sp, FR_ENTRY, ch), ch ? 1 : 0); if (ch) v_or(e, 0, XR(1)); }
            test_any(e, 0); jump_ir(e, CC_Z, q->imm + 1);
            v_xor(e, 0, XR(0));
            for (int ch = 0; ch < e->nchunk; ch++) v_store(e, fr(e, sp, FR_A, ch), 0);
            /* mov dword [r14 + iters], 0 */
            eb(e, 0x41); eb(e, 0xC7); modrm(e, 0, MEM(B_F, F_FRAMES + sp * FR_SIZE + FR_ITERS)); e32(e, 0);
            fs[sp].kind = IR_LOOP; fs[sp].endpc = q->imm2; fs[sp].loop_inst = pc; fs[sp].partial_outer = partial; sp++;
            partial = 1;
            break;
        }
        case IR_CONTJOIN:
            if (sp < 1 || fs[sp - 1].kind != IR_LOOP) { ok = 0; break; }
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, 0, fr(e, sp - 1, FR_A, ch)); v_andn(e, 0, fr(e, sp - 1, FR_ENTRY, ch)); v_store(e, fexec(e, ch), 0); }
            break;
        case IR_ENDLOOP: {
            if (sp < 1 || fs[sp - 1].kind != IR_LOOP) { ok = 0; break; }
            int d = sp - 1;
            for (int ch = 0; ch < e->nchunk; ch++) {
                v_load(e, 1, fr(e, d, FR_A, ch)); v_andn(e, 1, fr(e, d, FR_ENTRY, ch)); v_store(e, fexec(e, ch), 1);
                if (ch) v_or(e, 2, XR(1)); else v_mov(e, 2, 1);
            }
            test_any(e, 2);
            int out = g_jcc(e, CC_Z);
            eb(e, 0x41); eb(e, 0xFF); modrm(e, 0, MEM(B_F, F_FRAMES + d * FR_SIZE + FR_ITERS));               /* inc dword [iters] */
            eb(e, 0x41); eb(e, 0x81); modrm(e, 7, MEM(B_F, F_FRAMES + d * FR_SIZE + FR_ITERS)); e32(e, 65536);  /* cmp dword [iters], 65536 */
            jump_ir(e, CC_L, q->imm + 1);
            patch_here(e, out);
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, 0, fr(e, d, FR_ENTRY, ch)); v_store(e, fexec(e, ch), 0); }
            sp--;
            partial = fs[sp].partial_outer;
            break;
        }
        case IR_FUNC:
            if (sp >= MAX_DEPTH) { ok = 0; break; }
            for (int ch = 0; ch < e->nchunk; ch++) { v_load(e, 0, fexec(e, ch)); v_store(e, fr(e, sp, FR_ENTRY, ch), 0); }
            fs[sp].kind = IR_FUNC; fs[sp].endpc = q->imm; fs[sp].partial_outer = partial; sp++;
            break;
        case IR_BRK: case IR_BRKIF: case IR_CONT: case IR_RET: case IR_KILL: case IR_KILLIF: {
            int kill = op == IR_KILL || op == IR_KILLIF, ret = op == IR_RET, brk = op == IR_BRK || op == IR_BRKIF;
            /* the lanes that leave */
            for (int ch = 0; ch < e->nchunk; ch++) {
                v_load(e, 1, fexec(e, ch));
                if (op == IR_BRKIF) { cond_mask(e, 0, q, ch, 0); v_and(e, 1, XR(0)); }
                else if (op == IR_KILLIF) { cond_mask(e, 0, q, ch, 4); v_and(e, 1, XR(0)); }
                v_store(e, flanes(e, ch), 1);
                if (ch) v_or(e, 2, XR(1)); else v_mov(e, 2, 1);
            }
            test_any(e, 2);
            int skip = g_jcc(e, CC_Z);
            /* the frames this touches, innermost first */
            int stop = -1, stop_field = -1;        /* frame whose break / return mask collects the lanes */
            for (int i = sp - 1; i >= 0; i--) {
                if (fs[i].kind == IR_LOOP && !kill && !ret) { stop = i; stop_field = brk ? FR_A : -1; break; }
                if (fs[i].kind == IR_FUNC && ret) { stop = i; break; }
            }
            for (int ch = 0; ch < e->nchunk; ch++) {
                v_load(e, 1, flanes(e, ch));
                v_mov(e, 0, 1); v_andn(e, 0, fexec(e, ch)); v_store(e, fexec(e, ch), 0);
                if (ch) v_or(e, 2, XR(0)); else v_mov(e, 2, 0);
                if (kill) { vop2(e, 0, 0x10, 0, MEM(B_ENV, kill_off + ch * e->W)); v_or(e, 0, XR(1)); vop2(e, 0, 0x11, 0, MEM(B_ENV, kill_off + ch * e->W)); }
                for (int i = sp - 1; i > stop; i--) { v_mov(e, 0, 1); v_andn(e, 0, fr(e, i, FR_ENTRY, ch)); v_store(e, fr(e, i, FR_ENTRY, ch), 0); }
                if (stop >= 0 && stop_field >= 0) { v_load(e, 0, fr(e, stop, stop_field, ch)); v_or(e, 0, XR(1)); v_store(e, fr(e, stop, stop_field, ch), 0); }
            }
            /* nothing left to do in this frame */
            test_any(e, 2);
            if (sp > 0) { int go = g_jcc(e, CC_NZ); jump_ir(e, -1, fs[sp - 1].endpc); patch_here(e, go); }
            else if (kill || ret) { int go = g_jcc(e, CC_NZ); jump_ir(e, -1, END); patch_here(e, go); }
            patch_here(e, skip);
            /* which levels may now run with lanes missing */
            if (kill) { partial = 1; for (int i = 0; i < sp; i++) fs[i].partial_outer = 1; }
            else { partial = 1; for (int i = sp - 1; i > stop && i >= 0; i--) fs[i].partial_outer = 1; if (stop < 0) for (int i = 0; i < sp; i++) fs[i].partial_outer = 1; }
            break;
        }
        default: ok = 0; break;
        }
        if (sp > maxsp) maxsp = sp;
    }
    if (sp != 0) ok = 0;
    /* epilogue */
    e->label[END] = (int)e->n;
    g_vzeroupper(e);
    eb(e, 0x48); eb(e, 0x83); eb(e, 0xC4); eb(e, 40);
    g_pop(e, R15); g_pop(e, R14); g_pop(e, RBP); g_pop(e, RBX);
    eb(e, 0xC3);

    if (ok && !e->fail)
        for (int i = 0; i < e->nfix; i++) {
            int t = e->fix[i].target;
            if (t < 0 || t > END || e->label[t] < 0) { ok = 0; break; }
            s32 rel = (s32)(e->label[t] - (e->fix[i].pos + 4));
            memcpy(e->buf + e->fix[i].pos, &rel, 4);
        }
    if (ok && !e->fail) {
        j->memsize = (e->n + 4095) & ~(size_t)4095;
        j->mem = plat_exec_alloc(j->memsize);
        if (j->mem) {
            memcpy(j->mem, e->buf, e->n);
            plat_exec_ready(j->mem, j->memsize);
            j->fn = (void (*)(sw_reg *, sw_ir_env *, void *, const void *))j->mem;
            j->codesize = e->n; j->avx2 = e->avx;
            j->frame_size = F_FRAMES + (maxsp + 1) * FR_SIZE;
        } else ok = 0;
    }
    free(e->buf); free(e->label); free(e->fix);
    if (!ok || e->fail) { free(j); return NULL; }
    return j;
}

void sw_jit_run(const sw_jit *j, sw_reg *R, sw_ir_env *env)
{
    u8 raw[F_FRAMES + (MAX_DEPTH + 1) * FR_SIZE + 64];
    u32 *F = (u32 *)(((uintptr_t)raw + 63) & ~(uintptr_t)63);
    for (int l = 0; l < L; l++) { F[l] = 0xFFFFFFFFu; env->kill[l] = 0; }
    j->fn(R, env, F, jit_consts);
}

void sw_jit_free(sw_jit *j)
{
    if (!j) return;
    plat_exec_free(j->mem, j->memsize);
    free(j);
}
size_t sw_jit_code_size(const sw_jit *j) { return j ? j->codesize : 0; }
void sw_jit_stats(const sw_jit *j, int *inl, int *calls) { *inl = j ? j->inline_insts : 0; *calls = j ? j->call_insts : 0; }

/* ---- which instruction set ---- */
static void cpuid(u32 leaf, u32 sub, u32 r[4]) { __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub)); }
int sw_jit_cpu(void)
{
    static int level = -1;
    if (level >= 0) return level;
    u32 r[4];
    int lv = SW_JIT_SSE2;
    cpuid(0, 0, r);
    u32 maxleaf = r[0];
    cpuid(1, 0, r);
    int osxsave = (r[2] >> 27) & 1, avx = (r[2] >> 28) & 1;
    if (osxsave && avx && maxleaf >= 7) {
        u32 xa, xd;
        __asm__ volatile("xgetbv" : "=a"(xa), "=d"(xd) : "c"(0));
        (void)xd;
        cpuid(7, 0, r);
        if ((xa & 6) == 6 && (r[1] & (1u << 5))) lv = SW_JIT_AVX2;      /* the OS saves ymm; AVX2 */
    }
    level = lv;
    return lv;
}

static int g_mode = -1;
void sw_jit_set_mode(int mode) { g_mode = mode; }
int sw_jit_mode(void)
{
    if (g_mode < 0) {
        int m = sw_jit_cpu();
        const char *v = getenv("PGL_JIT");
        if (v) {
            if (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "interp")) m = SW_JIT_OFF;
            else if (!strcmp(v, "sse2")) m = SW_JIT_SSE2;
            else if (!strcmp(v, "avx2") && sw_jit_cpu() >= SW_JIT_AVX2) m = SW_JIT_AVX2;
        }
        g_mode = m;
        v = getenv("PGL_JIT_VERIFY");
        sw_jit_verify_on = v && v[0] == '1';
    }
    return g_mode;
}

/* ---- verification (PGL_JIT_VERIFY=1, the conformance run): every execution also goes through the interpreter ---- */
static volatile long g_checked, g_mismatch;
int sw_jit_verify_on;
/* bit-identical, except that two NaNs are equal whatever their sign and payload (which operand's NaN an
 * instruction propagates depends on the operand order the C compiler chose for the interpreter) */
int sw_regs_equal(const sw_reg *a, const sw_reg *b, int nregs, int *reg, int *comp, int *lane)
{
    if (!memcmp(a, b, sizeof(sw_reg) * (size_t)nregs)) return 1;
    for (int r = 0; r < nregs; r++) {
        if (!memcmp(&a[r], &b[r], sizeof(sw_reg))) continue;
        for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) {
            u32 x = f2u(a[r].r[c][l]), y = f2u(b[r].r[c][l]);
            if (x == y || ((x & 0x7FFFFFFFu) > 0x7F800000u && (y & 0x7FFFFFFFu) > 0x7F800000u)) continue;
            if (reg) { *reg = r; *comp = c; *lane = l; }
            return 0;
        }
    }
    return 1;
}
void sw_jit_run_verified(const sw_jit *j, const ir_prog *p, sw_reg *R, sw_ir_env *env)
{
    size_t n = sizeof(sw_reg) * (size_t)p->nregs;
    sw_reg *copy = pgl_aligned_alloc(n);
    memcpy(copy, R, n);
    sw_ir_env e2 = *env;
    sw_ir_exec(p, copy, &e2);
    sw_jit_run(j, R, env);
    __atomic_add_fetch(&g_checked, 1, __ATOMIC_RELAXED);
    int r = 0, c = 0, l = 0, same = sw_regs_equal(copy, R, p->nregs, &r, &c, &l), samek = !memcmp(e2.kill, env->kill, sizeof e2.kill);
    if (!same || !samek) {
        if (__atomic_add_fetch(&g_mismatch, 1, __ATOMIC_RELAXED) <= 5) {
            if (!same) plat_log("JIT mismatch: r%d.%c lane %d: interpreter %08x jit %08x (%d instructions)\n", r, "xyzw"[c], l, f2u(copy[r].r[c][l]), f2u(R[r].r[c][l]), p->ncode);
            else plat_log("JIT mismatch: the discard masks differ (%d instructions)\n", p->ncode);
        }
    }
    pgl_aligned_free(copy);
}
void sw_jit_verify_stats(u64 *checked, u64 *mismatch) { *checked = (u64)g_checked; *mismatch = (u64)g_mismatch; }

#else  /* not x86-64: the interpreter only */

sw_jit *sw_jit_compile(const ir_prog *p, int avx2) { (void)p; (void)avx2; return NULL; }
void sw_jit_run(const sw_jit *j, sw_reg *R, sw_ir_env *env) { (void)j; (void)R; (void)env; }
void sw_jit_free(sw_jit *j) { (void)j; }
size_t sw_jit_code_size(const sw_jit *j) { (void)j; return 0; }
void sw_jit_stats(const sw_jit *j, int *inl, int *calls) { (void)j; *inl = *calls = 0; }
int sw_jit_cpu(void) { return 0; }
void sw_jit_set_mode(int mode) { (void)mode; }
int sw_jit_mode(void) { return 0; }
int sw_jit_verify_on;
int sw_regs_equal(const sw_reg *a, const sw_reg *b, int nregs, int *reg, int *comp, int *lane) { (void)reg; (void)comp; (void)lane; return !memcmp(a, b, sizeof(sw_reg) * (size_t)nregs); }
void sw_jit_run_verified(const sw_jit *j, const ir_prog *p, sw_reg *R, sw_ir_env *env) { (void)j; sw_ir_exec(p, R, env); }
void sw_jit_verify_stats(u64 *checked, u64 *mismatch) { *checked = *mismatch = 0; }

#endif
