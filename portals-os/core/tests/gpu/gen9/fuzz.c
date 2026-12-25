/*
 * fuzz.c - random shader programs through the Gen9 compiler and the EU
 * interpreter, compared with the IR interpreter of the software rasteriser
 * (sw_exec.c), pixel by pixel on the raw register values:
 *   1. every data opcode alone in 40 variants (write masks, swizzles,
 *      modifiers, aliasing): exact ones bit for bit, transcendental ones and
 *      divisions within a tolerance (the EU's math functions are
 *      approximations: what a real GPU returns there is not tested here);
 *   2. random programs with nested IF / LOOP / FUNC, BRK, CONT, RET, KILL,
 *      indexed loads and stores: bit for bit, SIMD16, SIMD8, and SIMD8 with a
 *      small register file (everything spills).
 * The generator is the one of the JIT's test (tests/opengl/conf/jittest.c).
 */
#include <xmmintrin.h>
#define main jit_main
#include "../../opengl/conf/jittest.c"
#undef main
#include "gen9.h"
#include "sim_ws.h"

extern void (*gen9_rt_hook)(int x, int y, int rt, const unsigned c[4]);
static u32 got[8][16][4]; static u8 wrote[8][16];
static void on_rt(int x, int y, int rt, const unsigned c[4]) { if (x < 4 && y < 4) { int l = y * 4 + x; memcpy(got[rt][l], c, 16); wrote[rt][l] = 1; } }

#define FC (NREG)                    /* gl_FragCoord's register, then a scratch one */
#define NSLOT (NUNI + 16 * NIN)
static pgl_driver *drv; static drv_image *col[8];
static float U2[NSLOT][4];

static const u8 exact_f[] = { IR_MOV, IR_ADD, IR_MUL, IR_MAD, IR_FLOOR, IR_CEIL, IR_FRACT, IR_TRUNC, IR_ROUND, IR_LRP, IR_STEP, IR_SLT, IR_SLE, IR_SGT, IR_SGE, IR_SEQ, IR_SNE, IR_AND, IR_OR, IR_XOR, IR_NOT, IR_SEL,
    IR_ISNAN, IR_ISINF, IR_DP2, IR_DP3, IR_DP4, IR_ANY2, IR_ANY3, IR_ANY4, IR_ALL2, IR_ALL3, IR_ALL4, IR_EQ2, IR_EQ3, IR_EQ4, IR_LDA, IR_STA, IR_LDU, IR_SIGN, IR_DDX, IR_DDY };
static const u8 approx_f[] = { IR_DIV, IR_MIN, IR_MAX, IR_CLAMP, IR_MOD, IR_RCP, IR_RSQ, IR_SQRT, IR_EXP2, IR_LOG2, IR_POW, IR_EXP, IR_LOG, IR_SIN, IR_COS, IR_TAN, IR_ASIN, IR_ACOS, IR_ATAN, IR_ATAN2, IR_SSTEP,
    IR_IDIV, IR_IMOD, IR_BAND, IR_BOR, IR_BXOR, IR_BNOT, IR_SHL, IR_SHR, IR_ROUNDEVEN, IR_MATINV, IR_MATDET };
static int is_in(const u8 *t, int n, int op) { for (int i = 0; i < n; i++) if (t[i] == op) return 1; return 0; }

/* gl_FragCoord -> the lane, the inputs out of the uniforms; then the program */
static void wrap(gen *g, const gen *body)
{
    static const float dummy[1] = { 0 }; (void)dummy;
    ir_inst *q = emit(g, IR_FLOOR); q->dst = FC; q->src[0] = FC; q->wmask = 3;
    q = emit(g, IR_MAD); q->dst = FC + 1; q->wmask = 1; q->src[0] = FC; q->swz[0] = 0x55; q->src[1] = FC + 2; q->src[2] = FC;        /* y * 4 + x */
    for (int i = 0; i < NIN; i++) { q = emit(g, IR_LDU); q->dst = (u16)i; q->wmask = 15; q->src[0] = FC + 1; q->imm = NUNI + i; q->imm2 = 16; q->imm3 = NIN; }
    int d = g->n;
    for (int i = 0; i < body->n; i++) {
        ir_inst *o = emit(g, 0); *o = body->code[i];
        if (o->op >= IR_IF) { if (o->op == IR_IF || o->op == IR_ELSE || o->op == IR_LOOP || o->op == IR_ENDLOOP || o->op == IR_FUNC) { o->imm += d; if (o->op == IR_IF || o->op == IR_LOOP) o->imm2 += d; } }
        if (o->op == IR_LDA || o->op == IR_STA || o->op == IR_LDU) { o->src[0] = NIN - 3; o->mod = 0; }      /* an index that converts the same way everywhere */
        if (o->op == IR_LDU) o->src[1] = o->src[2] = 0;
    }
}

static int few;                      /* use few registers, so that the SIMD16 kernel fits */
static int fewer(int r) { return r < NIN ? (r == NIN - 3 ? r : r % 2) : r >= NIN + NCONST && r < NREG - 12 ? NIN + NCONST + r % 3 : r; }
static int run_one(gen *body, int strict, float tol, const char *what, int index)
{
    gen g = { 0 };
    ir_const consts[NCONST + 1] = { { NIN, { 0, 0, 0, 0 } }, { NIN + 1, { 1, 1, 1, 1 } }, { NIN + 2, { 3, 3, 3, 3 } }, { NIN + 3, { 2, 2, 2, 2 } }, { FC + 2, { 4, 4, 4, 4 } } };
    wrap(&g, body);
    glsl_program gp; memset(&gp, 0, sizeof gp);
    ir_inst v; memset(&v, 0, sizeof v); v.op = IR_MOV; v.wmask = 15; v.dst = 1; v.swz[0] = v.swz[1] = v.swz[2] = SWZ_XYZW; v.src[1] = v.src[2] = 2;
    gp.vs.code = &v; gp.vs.ncode = 1; gp.vs.nregs = 3; gp.vs.nin = 1; gp.nvs_in = 1; gp.pos_reg = 1; gp.psize_reg = gp.clipdist_reg = gp.clipvertex_reg = gp.depth_reg = -1;
    gp.fs.code = g.code; gp.fs.ncode = g.n; gp.fs.nregs = NREG + 3; gp.fs.nin = 0; gp.fs.consts = consts; gp.fs.nconsts = NCONST + 1; gp.nslots = NSLOT;
    for (int i = 0; i < g.n; i++) if (g.code[i].op == IR_KILL || g.code[i].op == IR_KILLIF) gp.fs.uses_kill = 1;
    gp.nfs_in = 1; gp.fs_in[0].reg = FC; gp.fs_in[0].src = PGL_FIN_FRAGCOORD;
    if (few) for (int i = 2 + NIN; i < g.n; i++) {
             if (g.code[i].op != IR_LDA && g.code[i].op != IR_STA) { ir_inst *q = &g.code[i]; q->dst = (u16)fewer(q->dst); for (int k = 0; k < 3; k++) q->src[k] = (u16)fewer(q->src[k]); }
             else { g.code[i].op = IR_MOV; g.code[i].imm = 0; g.code[i].dst = (u16)fewer(g.code[i].dst); g.code[i].src[0] = 0; g.code[i].src[1] = g.code[i].src[2] = 0; }
    }
    int regs[8];
    for (int i = 0; i < 8; i++) { regs[i] = NIN + NCONST + rn(NREG - 12 - NIN - NCONST); if (few) regs[i] = fewer(regs[i]); }
    if (body->n == 1) regs[0] = body->code[0].op == IR_STA ? ARR_BASE + rn(4) : body->code[0].dst;
    for (int i = 0; i < 8; i++) gp.color_reg[i] = regs[i];
    /* registers start as 0 in both */
    gen z = { 0 };
    for (int r = NIN + NCONST; r < NREG; r++) { ir_inst *q = emit(&z, IR_MOV); q->dst = (u16)r; q->wmask = 15; q->src[0] = (u16)(r >= MAT_BASE && r < MAT_BASE + 4 ? r - MAT_BASE : r % 3 ? rn(NIN) : NIN + rn(4)); }
    /* put them after the loads (fixed length prefix) */
    { int d = 2 + NIN; gen h = { 0 };
      for (int i = 0; i < d; i++) *emit(&h, 0) = g.code[i];
      for (int i = 0; i < z.n; i++) *emit(&h, 0) = z.code[i];
      for (int i = d; i < g.n; i++) { ir_inst *o = emit(&h, 0); *o = g.code[i]; if (o->op == IR_IF || o->op == IR_ELSE || o->op == IR_LOOP || o->op == IR_ENDLOOP || o->op == IR_FUNC) { o->imm += z.n; if (o->op == IR_IF || o->op == IR_LOOP) o->imm2 += z.n; } }
      free(g.code); free(z.code); g = h; gp.fs.code = g.code; gp.fs.ncode = g.n; }

    /* the reference: 16 lanes in the software rasteriser's 2x2 quad order */
    static const u8 dx[16] = { 0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3 }, dy[16] = { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3 };
    sw_reg *R = pgl_aligned_alloc(sizeof(sw_reg) * (NREG + 4));
    sw_ir_load(&gp.fs, R, (const float (*)[4])U2);
    for (int l = 0; l < 16; l++) { R[FC].r[0][l] = (float)dx[l] + 0.5f; R[FC].r[1][l] = (float)dy[l] + 0.5f; }
    sw_ir_env env; memset(&env, 0, sizeof env); env.uniforms = (const float (*)[4])U2; env.fragment = 1; env.ddy_sign = 1;
    unsigned csr = _mm_getcsr(); _mm_setcsr(csr | 0x8040);           /* denormals are zero, as in the EU's default mode */
    sw_ir_exec(&gp.fs, R, &env);
    _mm_setcsr(csr);

    pgl_draw_state st; memset(&st, 0, sizeof st);
    for (int i = 0; i < 8; i++) st.color[i] = col[i];
    st.fb_width = st.fb_height = 4; st.vp_w = st.vp_h = 4; st.depth_far = 1; st.poly_front = st.poly_back = GL_FILL; st.color_mask = 15; st.line_width = st.point_size = 1; st.alpha_func = GL_ALWAYS;
    st.uniforms = (const float (*)[4])U2; st.nslots = NSLOT;
    static const float pos[3][4] = { { -1, -1, 0, 1 }, { 7, -1, 0, 1 }, { -1, 7, 0, 1 } };
    pgl_draw dr; memset(&dr, 0, sizeof dr); dr.mode = GL_TRIANGLES; dr.count = dr.nverts = 3; dr.attr[0] = pos;
    st.program = drv->program_create(drv, &gp);
    memset(wrote, 0, sizeof wrote);
    gen9_stats a, b; gen9_driver_stats(drv, &a);
    drv->draw(drv, &st, &dr); drv->flush(drv);
    gen9_driver_stats(drv, &b);
    drv->program_destroy(drv, st.program);
    int bad = 0;
    if (b.sw_draws != a.sw_draws || b.lost) { printf("FAIL gen9 fuzz: %s %d was not drawn by the GPU path: %s\n", what, index, b.last_reason); bad = 1; }
    for (int l = 0; l < 16 && !bad; l++) {
        int px = dy[l] * 4 + dx[l], dead = env.kill[l] != 0;
        for (int k = 0; k < 8 && !bad; k++) {
            if (wrote[k][px] == dead) { printf("FAIL gen9 fuzz: %s %d: pixel %d %s\n", what, index, px, dead ? "should have been discarded" : "was not written"); bad = 1; break; }
            if (dead) continue;
            for (int c = 0; c < 4; c++) {
                u32 x = f2u(R[regs[k]].r[c][l]), y = got[k][px][c]; float fx = u2f(x), fy = u2f(y);
                if (x == y || (!strict && fx != fx && fy != fy)) continue;
                if (what[0] == 'F' && what[1] == 'T' && x == 0x80000000u) continue;      /* out of range: the EU saturates, x86 has one value for all */
                if (!strict && fx == fy) continue;                    /* 0 and -0 */
                if (tol > 0 && (pgl_fabs(fx - fy) <= tol * (1.0f + pgl_fabs(fx)) || pgl_fabs(fx) > 1e15f || fx != fx || pgl_fabs(fx) > 1e30f)) continue;       /* huge and undefined results: not compared */
                printf("FAIL gen9 fuzz: %s %d: r%d.%c pixel %d: %08x (%g), EU %08x (%g)\n", what, index, regs[k], "xyzw"[c], px, x, fx, y, fy); bad = 1; break;
            }
        }
    }
    static int shown;
    if (bad && shown++ < 2) ir_dump(&gp.fs, line_out, NULL);
    free(g.code); pgl_aligned_free(R);
    return bad;
}

int main(int argc, char **argv)
{
    int programs = argc > 1 ? atoi(argv[1]) : 600;
    if (argc > 2) rs = (u32)strtoul(argv[2], NULL, 0) | 1;
    gen9_rt_hook = on_rt;
    drv = gen9_driver_create(sim_winsys());
    for (int i = 0; i < 8; i++) col[i] = drv->image_create(drv, 4, 4, PGL_FMT_BGRA8);
    int fails = 0, n = 0;
    for (int oi = 0; oi < NDATA; oi++) {
        int op = data_ops[oi], ex = is_in(exact_f, sizeof exact_f, op), ap = is_in(approx_f, sizeof approx_f, op);
        if (op >= IR_TEX && op <= IR_TXS) continue;                  /* textures: the scenes */
        for (int rep = 0; rep < 40; rep++) {
            for (int i = 0; i < NSLOT; i++) for (int c = 0; c < 4; c++) U2[i][c] = op >= IR_IDIV && op <= IR_SHR ? (float)(1 + rn(op >= IR_SHL ? 12 : 3000)) : ap ? (float)(rn(4000) + 1) * 0.001f : rf();
            for (int l = 0; l < 16; l++) for (int c = 0; c < 4; c++) U2[NUNI + l * NIN + NIN - 3][c] = ap ? U2[NUNI + l * NIN + NIN - 3][c] : (float)(rn(7) - 1);
            if (op == IR_MATINV || op == IR_MATDET) for (int l = 0; l < 16; l++) for (int c = 0; c < 4; c++) U2[NUNI + l * NIN + c][c] += 9.0f;      /* well-conditioned */
            gen g = { 0 }; g_int_family = oi >= NFLOAT; gen_data(&g, op);
            if (rep < 15) g.code[0].wmask = (u8)(rep + 1);
            if (ap) { if (op >= IR_IDIV && op <= IR_SHR) g.code[0].mod = 0; else g.code[0].mod &= (u8)~(MOD_NEG(0) | MOD_NEG(1) | MOD_NEG(2)); }
            float tol = ex || g_int_family ? 0 : (op == IR_MATINV ? 0.02f : 2e-4f);
            fails += run_one(&g, g_int_family, tol, ir_op_name(op), rep); n++;
            free(g.code);
        }
    }
    printf("%s gen9 fuzz: %d single-instruction programs, EU code against the IR interpreter: %d differ\n", fails ? "FAIL" : "PASS", n, fails);
    int modes_fail = 0;
    for (int mode = 0; mode < 3; mode++) {
        gen9_simd8_only = mode > 0; gen9_grf_limit = mode == 2 ? 34 : 0; few = mode == 0; unsigned long long wide = sim_total()->ps16_threads;
        int f = 0, ctl = 0; long insts = 0; unsigned long long sc = sim_total()->scratch_msgs;
        for (int i = 0; i < programs; i++) {
            for (int s = 0; s < NSLOT; s++) for (int c = 0; c < 4; c++) U2[s][c] = i & 1 ? rf() : u2f(rn(3) ? (u32)rn(200) - 60 : rnd());
            for (int l = 0; l < 16; l++) for (int c = 0; c < 4; c++) U2[NUNI + l * NIN + NIN - 3][c] = (float)(rn(7) - 1);
            gen g = { 0 }; g_int_family = 1;
            gen_block(&g, 0, 0, 0, 4 + rn(28));
            if (i & 1) for (int k = 0; k < g.n; k++) if (g.code[k].op < IR_IF && !is_in(exact_f, sizeof exact_f, g.code[k].op)) g.code[k].op = exact_f[rn(30)];         /* a float program */
            for (int k = 0; k < g.n; k++) if (g.code[k].op == IR_FTOI || g.code[k].op == IR_FTOU) g.code[k].op = IR_ISUB;
            for (int k = 0; k < g.n; k++) if (g.code[k].op >= IR_IF) ctl++;
            insts += g.n;
            f += run_one(&g, !(i & 1), 0, "random program", i);
            free(g.code);
        }
        static const char *const mn[] = { "SIMD16", "SIMD8", "SIMD8 with 34 registers" };
        printf("%s gen9 fuzz: %d random programs (%ld IR instructions, %d of them control flow), %s%s: %d differ\n", f ? "FAIL" : "PASS", programs, insts, ctl, mn[mode], mode == 2 ? (sim_total()->scratch_msgs > sc ? ", spilling" : ", but nothing spilled") : "", f);
        if (mode == 0) printf("   %llu of them ran as SIMD16\n", sim_total()->ps16_threads - wide);
        modes_fail += f;
    }
    const gen9_sim *s = sim_total();
    if (s->violations || s->faults) { printf("FAIL gen9 fuzz: the interpreter complains: %s\n", s->error); fails++; }
    printf("   EU opcodes executed:"); for (int i = 0; i < 256; i++) if (s->used_ops[i >> 5] >> (i & 31) & 1) printf(" %d", i);
    printf("; SIMD8 threads %llu, SIMD16 threads %llu\n", s->ps8_threads, s->ps16_threads);
    return fails || modes_fail;
}
