/*
 * jittest.c - differential test of the shader JIT (win32/opengl/src/sw_jit.c)
 * against the IR interpreter (sw_exec.c), on the build host:
 *   1. every data opcode alone, with every write mask, swizzles, modifiers
 *      and special values (zeros, infinities, NaN, huge numbers, integers);
 *   2. randomised IR programs: data instructions between random structured
 *      control flow (IF/ELSE, loops with BRK/BRKIF/CONT, inlined functions
 *      with RET, KILL/KILLIF), indexed loads and stores, texturing through
 *      a stub;
 * each in SSE2 and (when the CPU has it) AVX2, compared register by
 * register, bit for bit (two NaNs count as equal), plus the discard masks.
 * The shaders of the GLSL unit tests and of the conformance scenes are
 * compared by glsltest and by scenes-pgl under PGL_JIT_VERIFY=1.
 *
 *   jittest [PROGRAMS [SEED]]
 */
#include "sw.h"
#include <stdio.h>
#include <math.h>

static u32 rs = 12345;
static u32 rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static int rn(int n) { return (int)(rnd() % (u32)n); }
static float rf(void)
{
    static const float special[] = { 0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 3.0f, 255.0f, -7.0f, 1e-20f, 1e20f, -1e20f, 8388608.0f, 16777216.0f, 2147483648.0f,
                                     0.25f, 0.75f, 1.5f, -2.5f, 100000.0f, 7.0f, 15.0f, 31.0f };
    int k = rn(10);
    if (k == 0) return special[rn((int)(sizeof special / sizeof special[0]))];
    if (k == 1) { int q = rn(40); return q == 0 ? INFINITY : q == 1 ? -INFINITY : q == 2 ? NAN : (float)(rn(64) - 16); }
    if (k == 2) return (float)(rn(2000) - 1000) * 0.01f;
    if (k == 3) return (float)(rn(20) - 4);
    return ((float)(rnd() >> 8) / 16777216.0f) * 4.0f - 2.0f;
}

static void tex_stub(void *ctx, int unit, int op, int target, const float *const co[4], const float *const a1[4], const float *const a2[4], float out[4][SW_LANES], int fragment)
{
    (void)ctx; (void)target; (void)fragment;
    for (int l = 0; l < SW_LANES; l++) { out[0][l] = co[0][l] * 0.5f; out[1][l] = co[1][l] + a1[0][l]; out[2][l] = (float)(unit + op) + a2[1][l]; out[3][l] = 1; }
}

#define NIN 8
#define NCONST 4
#define NREG 44
#define NUNI 12
#define ARR_BASE 20              /* registers 20..23: an array for LDA / STA */
#define MAT_BASE 16              /* registers 16..19: a matrix */

typedef struct { ir_inst *code; int n, cap; } gen;
static ir_inst *emit(gen *g, int op)
{
    if (g->n == g->cap) { g->cap = g->cap ? g->cap * 2 : 64; g->code = realloc(g->code, sizeof(ir_inst) * (size_t)g->cap); }
    ir_inst *q = &g->code[g->n++];
    memset(q, 0, sizeof *q);
    q->op = (u8)op; q->swz[0] = q->swz[1] = q->swz[2] = SWZ_XYZW;
    return q;
}
static int rreg_src(void) { return rn(NREG); }
static int rreg_dst(void) { return NIN + NCONST + rn(NREG - 12 - NIN - NCONST); }  /* never an input, a constant or a loop counter */
static u8 rswz(void) { return rn(3) ? SWZ_XYZW : (u8)rnd(); }

static const u8 data_ops[] = {
    IR_MOV, IR_ADD, IR_MUL, IR_DIV, IR_MAD, IR_MIN, IR_MAX, IR_FLOOR, IR_CEIL, IR_FRACT, IR_TRUNC, IR_ROUND, IR_ROUNDEVEN, IR_SIGN, IR_MOD, IR_RCP, IR_RSQ,
    IR_SQRT, IR_EXP2, IR_LOG2, IR_POW, IR_EXP, IR_LOG, IR_SIN, IR_COS, IR_TAN, IR_ASIN, IR_ACOS, IR_ATAN, IR_ATAN2, IR_LRP, IR_CLAMP, IR_STEP, IR_SSTEP,
    IR_IDIV, IR_IMOD, IR_BAND, IR_BOR, IR_BXOR, IR_BNOT, IR_SHL, IR_SHR, IR_SLT, IR_SLE, IR_SGT, IR_SGE, IR_SEQ, IR_SNE, IR_AND, IR_OR, IR_XOR, IR_NOT,
    IR_SEL, IR_ISNAN, IR_ISINF, IR_DP2, IR_DP3, IR_DP4, IR_ANY2, IR_ANY3, IR_ANY4, IR_ALL2, IR_ALL3, IR_ALL4, IR_EQ2, IR_EQ3, IR_EQ4, IR_MATINV, IR_MATDET,
    IR_DDX, IR_DDY, IR_LDA, IR_STA, IR_LDU, IR_TEX, IR_TXB, IR_TXL, IR_TXD,
    IR_IADD, IR_ISUB, IR_IMUL, IR_INEG, IR_IMIN, IR_IMAX, IR_UMIN, IR_UMAX, IR_IAND, IR_IOR, IR_IXOR, IR_INOT, IR_ISHL, IR_ISHR, IR_USHR,
    IR_ILT, IR_IGE, IR_IEQ, IR_INE, IR_ULT, IR_UGE, IR_FLT, IR_FGE, IR_FEQ, IR_FNE, IR_ITOF, IR_UTOF, IR_FTOI, IR_FTOU, IR_MOVC,
};
#define NDATA ((int)(sizeof data_ops / sizeof data_ops[0]))
#define NFLOAT (NDATA - 30)          /* the float opcodes come first */
/* Programs are of one of two families, because which operand's NaN a float instruction propagates is the C
 * compiler's choice in the interpreter (so two NaNs compare equal), while integer instructions would turn a
 * NaN's sign or payload into ordinary numbers: "float" programs use the float opcodes; "integer" programs
 * use the raw-integer opcodes plus the float ones that cannot meet two different NaNs, and compare exactly. */
static const u8 int_ops[] = {
    IR_IADD, IR_ISUB, IR_IMUL, IR_INEG, IR_IMIN, IR_IMAX, IR_UMIN, IR_UMAX, IR_IAND, IR_IOR, IR_IXOR, IR_INOT, IR_ISHL, IR_ISHR, IR_USHR,
    IR_ILT, IR_IGE, IR_IEQ, IR_INE, IR_ULT, IR_UGE, IR_FLT, IR_FGE, IR_FEQ, IR_FNE, IR_ITOF, IR_UTOF, IR_FTOI, IR_FTOU, IR_MOVC,
    IR_MOV, IR_SEL, IR_SLT, IR_SGE, IR_SEQ, IR_SNE, IR_NOT, IR_AND, IR_OR, IR_ISNAN, IR_ISINF, IR_LDA, IR_STA, IR_LDU, IR_ANY3, IR_ALL4, IR_EQ3, IR_MOVC, IR_IADD, IR_ITOF,
};
#define NINT ((int)(sizeof int_ops / sizeof int_ops[0]))
static int g_int_family;
static int pick_op(void) { return g_int_family ? int_ops[rn(NINT)] : data_ops[rn(NFLOAT)]; }

static void gen_data(gen *g, int op)
{
    ir_inst *q = emit(g, op);
    q->dst = (u16)rreg_dst(); q->wmask = (u8)(1 + rn(15));
    for (int k = 0; k < 3; k++) { q->src[k] = (u16)rreg_src(); q->swz[k] = rswz(); }
    if (!rn(4) && !g_int_family) q->mod = (u8)(rnd() & (MOD_NEG(0) | MOD_NEG(1) | MOD_NEG(2) | MOD_ABS(0) | MOD_ABS(1) | MOD_ABS(2) | MOD_SAT));
    if (!rn(3)) q->src[rn(3)] = q->dst;                           /* aliasing */
    switch (op) {
    case IR_MATINV: case IR_MATDET: q->imm = 2 + rn(3); q->src[0] = MAT_BASE; q->dst = (u16)(NIN + NCONST); q->mod = 0; break;     /* dst: registers 12..15 */
    case IR_LDA: q->imm = ARR_BASE; q->imm2 = 4; q->imm3 = 1; break;
    case IR_STA: q->imm = ARR_BASE; q->imm2 = 4; q->imm3 = 1; break;
    case IR_LDU: q->imm = 2; q->imm2 = 5; q->imm3 = 2; break;
    case IR_TEX: case IR_TXB: case IR_TXL: case IR_TXD: q->imm = rn(NUNI); q->imm2 = PGL_TEX_2D; break;
    }
}
static void gen_cond(gen *g, ir_inst *q) { q->src[0] = (u16)rreg_src(); q->swz[0] = rswz(); }

/* a block of statements; in_loop / in_func: BRK / CONT / RET are allowed */
static void gen_block(gen *g, int depth, int in_loop, int in_func, int len)
{
    for (int i = 0; i < len; i++) {
        int k = rn(100);
        if (k < 62 || depth >= 5) { gen_data(g, pick_op()); continue; }
        if (k < 76) {
            int i_if = g->n;
            gen_cond(g, emit(g, IR_IF));
            gen_block(g, depth + 1, in_loop, in_func, 1 + rn(4));
            int i_else = -1;
            if (rn(2)) { i_else = g->n; emit(g, IR_ELSE); gen_block(g, depth + 1, in_loop, in_func, 1 + rn(4)); }
            int i_end = g->n;
            emit(g, IR_ENDIF);
            g->code[i_if].imm = i_else >= 0 ? i_else : i_end; g->code[i_if].imm2 = i_end;
            if (i_else >= 0) g->code[i_else].imm = i_end;
        } else if (k < 86) {
            /* for (cnt = 0; cnt < n; cnt++) body: the counter lives in a register nothing else writes (one per nesting level) */
            int cnt = NREG - 1 - 2 * depth, cnd = cnt - 1;
            ir_inst *q = emit(g, IR_MOV); q->dst = (u16)cnt; q->wmask = 1; q->src[0] = NIN;                   /* constant 0 */
            int i_loop = g->n;
            emit(g, IR_LOOP);
            q = emit(g, IR_SLT); q->dst = (u16)cnd; q->wmask = 1; q->src[0] = (u16)cnt; q->src[1] = (u16)(NIN + 2 + rn(2));   /* < 3 or < lane-dependent */
            q = emit(g, IR_BRKIF); q->src[0] = (u16)cnd;
            gen_block(g, depth + 1, 1, in_func, 1 + rn(4));
            int i_join = g->n;
            emit(g, IR_CONTJOIN);
            q = emit(g, IR_ADD); q->dst = (u16)cnt; q->wmask = 1; q->src[0] = (u16)cnt; q->src[1] = NIN + 1;  /* + 1 */
            int i_end = g->n;
            q = emit(g, IR_ENDLOOP); q->imm = i_loop;
            g->code[i_loop].imm = i_end; g->code[i_loop].imm2 = i_join;
        } else if (k < 91) {
            int i_f = g->n;
            emit(g, IR_FUNC);
            gen_block(g, depth + 1, 0, 1, 1 + rn(5));
            g->code[i_f].imm = g->n;
            emit(g, IR_ENDFUNC);
        } else if (k < 94) { if (in_loop && depth > 0) emit(g, rn(2) ? IR_BRK : IR_CONT); else gen_cond(g, emit(g, IR_KILLIF)); }
        else if (k < 96) { if (in_loop) gen_cond(g, emit(g, IR_BRKIF)); }
        else if (k < 98) { if (in_func || !rn(6)) emit(g, IR_RET); }
        else if (k < 99) gen_cond(g, emit(g, IR_KILLIF));
        else if (depth > 0) emit(g, IR_KILL);
    }
}

static void fill(sw_reg *R, int n)
{
    for (int r = 0; r < n; r++) for (int c = 0; c < 4; c++) for (int l = 0; l < SW_LANES; l++) R[r].r[c][l] = rf();
    /* the array index register values and the matrix stay random; the loop bound (constant 3) is per lane below */
}

static int run_case(const ir_prog *p, const float (*U)[4], int modes, const char *what, int index, int strict)
{
    sw_reg *init = pgl_aligned_alloc(sizeof(sw_reg) * (NREG + 1)), *Ri = pgl_aligned_alloc(sizeof(sw_reg) * (NREG + 1)), *Rj = pgl_aligned_alloc(sizeof(sw_reg) * (NREG + 1));
    fill(init, NREG);
    sw_ir_load(p, init, U);
    for (int l = 0; l < SW_LANES; l++) init[NIN + 3].r[0][l] = (float)(l % 5);       /* a loop bound that differs per lane */
    int bad = 0;
    sw_ir_env ei, ej;
    memset(&ei, 0, sizeof ei);
    ei.uniforms = U; ei.fragment = 1; ei.ddy_sign = 1; ei.tex = tex_stub;
    memcpy(Ri, init, sizeof(sw_reg) * NREG);
    sw_ir_exec(p, Ri, &ei);
    for (int mode = SW_JIT_SSE2; mode <= modes; mode++) {
        sw_jit *j = sw_jit_compile(p, mode == SW_JIT_AVX2);
        if (!j) { printf("FAIL jit: %s %d does not compile (%s)\n", what, index, mode == SW_JIT_AVX2 ? "AVX2" : "SSE2"); bad = 1; continue; }
        ej = ei;
        memset(ej.kill, 0xAA, sizeof ej.kill);
        memcpy(Rj, init, sizeof(sw_reg) * NREG);
        sw_jit_run(j, Rj, &ej);
        int r = 0, c = 0, l = 0;
        int same = sw_regs_equal(Ri, Rj, NREG, &r, &c, &l);
        if (strict && same && memcmp(Ri, Rj, sizeof(sw_reg) * NREG)) {
            same = 0;
            for (r = 0; r < NREG; r++) { for (c = 0; c < 4; c++) { for (l = 0; l < SW_LANES; l++) if (f2u(Ri[r].r[c][l]) != f2u(Rj[r].r[c][l])) break; if (l < SW_LANES) break; } if (c < 4) break; }
        }
        if (!same) {
            printf("FAIL jit: %s %d (%s): r%d.%c lane %d: interpreter %08x (%g), JIT %08x (%g)\n", what, index, mode == SW_JIT_AVX2 ? "AVX2" : "SSE2", r, "xyzw"[c], l,
                   f2u(Ri[r].r[c][l]), Ri[r].r[c][l], f2u(Rj[r].r[c][l]), Rj[r].r[c][l]);
            bad = 1;
        } else if (memcmp(ei.kill, ej.kill, sizeof ei.kill)) { printf("FAIL jit: %s %d (%s): the discard masks differ\n", what, index, mode == SW_JIT_AVX2 ? "AVX2" : "SSE2"); bad = 1; }
        sw_jit_free(j);
    }
    pgl_aligned_free(init); pgl_aligned_free(Ri); pgl_aligned_free(Rj);
    return bad;
}

static void line_out(const char *line, void *ctx) { (void)ctx; printf("      %s\n", line); }

int main(int argc, char **argv)
{
    int programs = argc > 1 ? atoi(argv[1]) : 3000;
    if (argc > 2) rs = (u32)strtoul(argv[2], NULL, 0) | 1;
    int modes = sw_jit_cpu();
    if (modes == SW_JIT_OFF) { printf("SKIP jit: not an x86-64 host\n"); return 0; }
    float (*U)[4] = calloc(NUNI + 1, 16);
    for (int i = 0; i < NUNI; i++) for (int c = 0; c < 4; c++) U[i][c] = rf();
    ir_const consts[NCONST] = { { NIN, { 0, 0, 0, 0 } }, { NIN + 1, { 1, 1, 1, 1 } }, { NIN + 2, { 3, 3, 3, 3 } }, { NIN + 3, { 2, 2, 2, 2 } } };
    ir_ubc ubc[2] = { { NIN - 1, 3 }, { NIN - 2, 7 } };
    int fails = 0, total = 0, shown = 0;
    long insts = 0, inl = 0, calls = 0;

    /* 1. every data opcode alone */
    for (int oi = 0; oi < NDATA; oi++)
        for (int rep = 0; rep < 60; rep++) {
            gen g = { 0 };
            g_int_family = oi >= NFLOAT;
            gen_data(&g, data_ops[oi]);
            if (rep < 15) g.code[0].wmask = (u8)(rep + 1);
            ir_prog p;
            memset(&p, 0, sizeof p);
            p.code = g.code; p.ncode = g.n; p.nregs = NREG; p.nin = NIN; p.consts = consts; p.nconsts = NCONST; p.ubc = ubc; p.nubc = 2;
            int bad = run_case(&p, (const float (*)[4])U, modes, ir_op_name(data_ops[oi]), rep, g_int_family);
            if (bad && shown < 4) { ir_dump(&p, line_out, NULL); shown++; }
            fails += bad; total++;
            free(g.code);
        }
    int op_fails = fails;
    printf("%s jit: %d data opcodes alone (60 variants each: write masks, swizzles, modifiers, aliasing), %s\n", op_fails ? "FAIL" : "PASS", NDATA,
           modes == SW_JIT_AVX2 ? "SSE2 and AVX2" : "SSE2 (this CPU has no AVX2)");

    /* 2. random programs */
    int prog_fails = 0, ctl = 0;
    for (int i = 0; i < programs; i++) {
        gen g = { 0 };
        g_int_family = i % 3 == 2;
        gen_block(&g, 0, 0, 0, 4 + rn(28));
        ir_prog p;
        memset(&p, 0, sizeof p);
        p.code = g.code; p.ncode = g.n; p.nregs = NREG; p.nin = NIN; p.consts = consts; p.nconsts = NCONST; p.ubc = ubc; p.nubc = 2;
        for (int k = 0; k < g.n; k++) if (g.code[k].op >= IR_IF) ctl++;
        insts += g.n;
        sw_jit *j = sw_jit_compile(&p, 0);
        if (j) { int a, b; sw_jit_stats(j, &a, &b); inl += a; calls += b; sw_jit_free(j); }
        int bad = run_case(&p, (const float (*)[4])U, modes, g_int_family ? "random integer program" : "random float program", i, g_int_family);
        if (bad && shown < 4) { ir_dump(&p, line_out, NULL); shown++; }
        prog_fails += bad; total++;
        free(g.code);
    }
    fails += prog_fails;
    printf("%s jit: %d random IR programs (%ld instructions, %d of them control flow; %ld compiled in line, %ld through the interpreter's instruction function)\n",
           prog_fails ? "FAIL" : "PASS", programs, insts, ctl, inl, calls);
    printf("== jit: %d of %d differential cases identical\n", total - fails, total);
    free(U);
    return fails ? 1 : 0;
}
