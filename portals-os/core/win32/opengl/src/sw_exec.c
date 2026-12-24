/*
 * sw_exec.c - the IR interpreter of the software backend.
 *
 * Runs one IR program on SW_LANES lanes at once (16 vertices, or the 4x4
 * pixel block of four 2x2 quads): registers are structures of arrays
 * (float r[4][SW_LANES]), every instruction is a short loop over the lanes
 * that the compiler vectorises (SSE2). Control flow uses per-lane masks: a
 * stack of IF / LOOP / FUNC frames; BRK, CONT, RET and KILL take lanes out
 * of the masks below them. While all lanes are active, results are written
 * directly; otherwise through the mask.
 */
#include "sw.h"

#define L SW_LANES
#define ALLBITS 0xFFFFFFFFu

typedef struct {
    u8  kind;                    /* IR_IF, IR_LOOP, IR_FUNC */
    int endpc, iters;
    u32 entry[L], a[L], cont[L]; /* a: IF condition / LOOP break lanes / FUNC return lanes */
} frame;

static inline int any_lane(const u32 *m) { u32 o = 0; for (int l = 0; l < L; l++) o |= m[l]; return o != 0; }
static inline int all_lanes(const u32 *m) { u32 a = ALLBITS; for (int l = 0; l < L; l++) a &= m[l]; return a == ALLBITS; }

void sw_ir_load(const ir_prog *p, sw_reg *R, const float (*uniforms)[4])
{
    for (int i = 0; i < p->nubc; i++) {
        const float *u = uniforms[p->ubc[i].slot];
        sw_reg *r = &R[p->ubc[i].reg];
        for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) r->r[c][l] = u[c];
    }
    for (int i = 0; i < p->nconsts; i++) {
        const float *u = p->consts[i].v;
        sw_reg *r = &R[p->consts[i].reg];
        for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) r->r[c][l] = u[c];
    }
}

static float det3(const float m[3][3])
{
    return m[0][0] * (m[1][1] * m[2][2] - m[2][1] * m[1][2]) - m[1][0] * (m[0][1] * m[2][2] - m[2][1] * m[0][2]) +
           m[2][0] * (m[0][1] * m[1][2] - m[1][1] * m[0][2]);
}
/* column-major n x n: out = inverse(m); returns the determinant */
float sw_mat_inverse(const float *m, float *out, int n)
{
    double a[4][8];
    double det = 1;
    for (int r = 0; r < n; r++) for (int c = 0; c < n; c++) { a[r][c] = m[c * n + r]; a[r][c + n] = r == c; }
    for (int i = 0; i < n; i++) {
        int piv = i;
        for (int r = i + 1; r < n; r++) if ((a[r][i] < 0 ? -a[r][i] : a[r][i]) > (a[piv][i] < 0 ? -a[piv][i] : a[piv][i])) piv = r;
        if (a[piv][i] == 0) { det = 0; for (int k = 0; k < n * n; k++) out[k] = 0; return 0; }
        if (piv != i) { for (int c = 0; c < 2 * n; c++) { double t = a[i][c]; a[i][c] = a[piv][c]; a[piv][c] = t; } det = -det; }
        det *= a[i][i];
        double inv = 1.0 / a[i][i];
        for (int c = 0; c < 2 * n; c++) a[i][c] *= inv;
        for (int r = 0; r < n; r++) if (r != i) { double f = a[r][i]; if (f != 0) for (int c = 0; c < 2 * n; c++) a[r][c] -= f * a[i][c]; }
    }
    for (int r = 0; r < n; r++) for (int c = 0; c < n; c++) out[c * n + r] = (float)a[r][c + n];
    return (float)det;
}

/* one data instruction (everything below IR_IF) on the lanes in `exec`; `full`: every lane is active */
static inline void exec_data(const ir_inst *q, sw_reg *R, sw_ir_env *env, const u32 *exec, int full)
{
    int op = q->op;
    const float *S[3][4];
    float sbuf[3][4][L];
    for (int k = 0; k < 3; k++) {
        const sw_reg *r = &R[q->src[k]];
        for (int c = 0; c < 4; c++) S[k][c] = r->r[SWZ(q->swz[k], c)];
        if (q->mod & (MOD_NEG(k) | MOD_ABS(k))) {
            int ab = q->mod & MOD_ABS(k), ng = q->mod & MOD_NEG(k);
            for (int c = 0; c < 4; c++) {
                const float *a = S[k][c];
                for (int l = 0; l < L; l++) { float v = a[l]; v = ab ? pgl_fabs(v) : v; sbuf[k][c][l] = ng ? -v : v; }
                S[k][c] = sbuf[k][c];
            }
        }
    }
    sw_reg *D = &R[q->dst];
    float tmp[4][L];
    int wm = q->wmask;
    int direct = full && q->dst != q->src[0] && q->dst != q->src[1] && q->dst != q->src[2] && !(q->mod & MOD_SAT);
    float (*O)[L] = direct ? D->r : tmp;

    #define EACH for (int c = 0; c < 4; c++) if (wm & (1 << c))
    #define OP1(expr) EACH { const float *a = S[0][c]; float *o = O[c]; for (int l = 0; l < L; l++) { float x = a[l]; o[l] = (expr); } } break
    #define OP2(expr) EACH { const float *a = S[0][c], *b = S[1][c]; float *o = O[c]; for (int l = 0; l < L; l++) { float x = a[l], y = b[l]; o[l] = (expr); } } break
    #define OP3(expr) EACH { const float *a = S[0][c], *b = S[1][c], *d = S[2][c]; float *o = O[c]; for (int l = 0; l < L; l++) { float x = a[l], y = b[l], z = d[l]; o[l] = (expr); } } break
    #define RED(n, init, step, fin) { float acc[L]; for (int l = 0; l < L; l++) acc[l] = (init); \
        for (int k = 0; k < (n); k++) { const float *a = S[0][k], *b = S[1][k]; (void)b; for (int l = 0; l < L; l++) { float x = a[l], y = b[l]; (void)y; acc[l] = (step); } } \
        EACH { float *o = O[c]; for (int l = 0; l < L; l++) o[l] = (fin); } } break

    #define IOP1(expr) EACH { const u32 *a = (const u32 *)S[0][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) { u32 x = a[l]; o[l] = (u32)(expr); } } break
    #define IOP2(expr) EACH { const u32 *a = (const u32 *)S[0][c], *b = (const u32 *)S[1][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) { u32 x = a[l], y = b[l]; o[l] = (u32)(expr); } } break
    #define MSK(cond) ((cond) ? ALLBITS : 0u)

    switch (op) {
    case IR_NOP: return;
    /* raw 32-bit integers and masks */
    case IR_IADD: IOP2(x + y);
    case IR_ISUB: IOP2(x - y);
    case IR_IMUL: IOP2(x * y);
    case IR_INEG: IOP1(0u - x);
    case IR_IMIN: IOP2((s32)x < (s32)y ? x : y);
    case IR_IMAX: IOP2((s32)x > (s32)y ? x : y);
    case IR_UMIN: IOP2(x < y ? x : y);
    case IR_UMAX: IOP2(x > y ? x : y);
    case IR_IAND: IOP2(x & y);
    case IR_IOR: IOP2(x | y);
    case IR_IXOR: IOP2(x ^ y);
    case IR_INOT: IOP1(~x);
    case IR_ISHL: IOP2(x << (y & 31));
    case IR_ISHR: IOP2((u32)((s32)x >> (y & 31)));
    case IR_USHR: IOP2(x >> (y & 31));
    case IR_ILT: IOP2(MSK((s32)x < (s32)y));
    case IR_IGE: IOP2(MSK((s32)x >= (s32)y));
    case IR_IEQ: IOP2(MSK(x == y));
    case IR_INE: IOP2(MSK(x != y));
    case IR_ULT: IOP2(MSK(x < y));
    case IR_UGE: IOP2(MSK(x >= y));
    case IR_FLT: EACH { const float *a = S[0][c], *b = S[1][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) o[l] = MSK(a[l] < b[l]); } break;
    case IR_FGE: EACH { const float *a = S[0][c], *b = S[1][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) o[l] = MSK(a[l] >= b[l]); } break;
    case IR_FEQ: EACH { const float *a = S[0][c], *b = S[1][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) o[l] = MSK(a[l] == b[l]); } break;
    case IR_FNE: EACH { const float *a = S[0][c], *b = S[1][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) o[l] = MSK(a[l] != b[l]); } break;
    case IR_ITOF: EACH { const s32 *a = (const s32 *)S[0][c]; float *o = O[c]; for (int l = 0; l < L; l++) o[l] = (float)a[l]; } break;
    case IR_UTOF: EACH { const u32 *a = (const u32 *)S[0][c]; float *o = O[c]; for (int l = 0; l < L; l++) o[l] = (float)a[l]; } break;
    case IR_FTOI: EACH { const float *a = S[0][c]; s32 *o = (s32 *)O[c]; for (int l = 0; l < L; l++) o[l] = (s32)a[l]; } break;
    case IR_FTOU: EACH { const float *a = S[0][c]; u32 *o = (u32 *)O[c]; for (int l = 0; l < L; l++) { float x = a[l]; o[l] = x >= 4294967296.0f ? ALLBITS : x > 0.0f ? (u32)(s64)x : 0u; } } break;
    case IR_MOVC: EACH { const u32 *a = (const u32 *)S[0][c], *b = (const u32 *)S[1][c], *d = (const u32 *)S[2][c]; u32 *o = (u32 *)O[c];
                         for (int l = 0; l < L; l++) o[l] = a[l] ? b[l] : d[l]; } break;
    case IR_MOV: OP1(x);
    case IR_ADD: OP2(x + y);
    case IR_MUL: OP2(x * y);
    case IR_DIV: OP2(x / y);
    case IR_MAD: OP3(x * y + z);
    case IR_MIN: OP2(y < x ? y : x);
    case IR_MAX: OP2(x < y ? y : x);
    case IR_FLOOR: OP1(pgl_floor(x));
    case IR_CEIL: OP1(pgl_ceil(x));
    case IR_FRACT: OP1(x - pgl_floor(x));
    case IR_TRUNC: OP1(pgl_trunc(x));
    case IR_ROUND: OP1(pgl_floor(x + 0.5f));
    case IR_ROUNDEVEN: EACH { const float *a = S[0][c]; float *o = O[c]; for (int l = 0; l < L; l++) { float x = a[l], r = pgl_floor(x + 0.5f); if (r - x == 0.5f && ((s32)r & 1)) r -= 1.0f; o[l] = r; } } break;
    case IR_SIGN: OP1((float)(x > 0.0f) - (float)(x < 0.0f));
    case IR_MOD: OP2(x - y * pgl_floor(x / y));
    case IR_RCP: OP1(1.0f / x);
    case IR_RSQ: OP1(1.0f / pgl_sqrt(x));
    case IR_SQRT: OP1(pgl_sqrt(x));
    case IR_EXP2: OP1(pgl_exp2(x));
    case IR_LOG2: OP1(pgl_log2(x));
    case IR_POW: OP2(pgl_pow(x, y));
    case IR_EXP: OP1(pgl_exp(x));
    case IR_LOG: OP1(pgl_log(x));
    case IR_SIN: OP1(pgl_sin(x));
    case IR_COS: OP1(pgl_cos(x));
    case IR_TAN: EACH { const float *a = S[0][c]; float *o = O[c]; for (int l = 0; l < L; l++) { float sn, cs; pgl_sincos(a[l], &sn, &cs); o[l] = sn / cs; } } break;
    case IR_ASIN: OP1(pgl_asin(x));
    case IR_ACOS: OP1(pgl_acos(x));
    case IR_ATAN: OP1(pgl_atan(x));
    case IR_ATAN2: OP2(pgl_atan2(x, y));
    case IR_LRP: OP3(z + x * (y - z));
    case IR_CLAMP: OP3(pgl_min(pgl_max(x, y), z));
    case IR_STEP: OP2(y >= x ? 1.0f : 0.0f);
    case IR_SSTEP: EACH { const float *a = S[0][c], *b = S[1][c], *d = S[2][c]; float *o = O[c];
                          for (int l = 0; l < L; l++) { float t = pgl_clampf((d[l] - a[l]) / (b[l] - a[l]), 0.0f, 1.0f); o[l] = t * t * (3.0f - 2.0f * t); } } break;
    case IR_IDIV: OP2(pgl_trunc(x / y));
    case IR_IMOD: OP2(x - y * pgl_trunc(x / y));
    case IR_BAND: OP2((float)((s32)x & (s32)y));
    case IR_BOR: OP2((float)((s32)x | (s32)y));
    case IR_BXOR: OP2((float)((s32)x ^ (s32)y));
    case IR_BNOT: OP1((float)(~(s32)x));
    case IR_SHL: OP2((float)((s32)x << ((s32)y & 31)));
    case IR_SHR: OP2((float)((s32)x >> ((s32)y & 31)));
    case IR_SLT: OP2(x < y ? 1.0f : 0.0f);
    case IR_SLE: OP2(x <= y ? 1.0f : 0.0f);
    case IR_SGT: OP2(x > y ? 1.0f : 0.0f);
    case IR_SGE: OP2(x >= y ? 1.0f : 0.0f);
    case IR_SEQ: OP2(x == y ? 1.0f : 0.0f);
    case IR_SNE: OP2(x != y ? 1.0f : 0.0f);
    case IR_AND: OP2((x != 0.0f) & (y != 0.0f) ? 1.0f : 0.0f);
    case IR_OR: OP2((x != 0.0f) | (y != 0.0f) ? 1.0f : 0.0f);
    case IR_XOR: OP2((x != 0.0f) != (y != 0.0f) ? 1.0f : 0.0f);
    case IR_NOT: OP1(x == 0.0f ? 1.0f : 0.0f);
    case IR_SEL: OP3(x != 0.0f ? y : z);
    case IR_ISNAN: OP1(x != x ? 1.0f : 0.0f);
    case IR_ISINF: OP1((f2u(x) & 0x7FFFFFFFu) == 0x7F800000u ? 1.0f : 0.0f);
    case IR_DP2: RED(2, 0.0f, acc[l] + x * y, acc[l]);
    case IR_DP3: RED(3, 0.0f, acc[l] + x * y, acc[l]);
    case IR_DP4: RED(4, 0.0f, acc[l] + x * y, acc[l]);
    case IR_ANY2: case IR_ANY3: case IR_ANY4: RED(op - IR_ANY2 + 2, 0.0f, (acc[l] != 0.0f) | (x != 0.0f) ? 1.0f : 0.0f, acc[l]);
    case IR_ALL2: case IR_ALL3: case IR_ALL4: RED(op - IR_ALL2 + 2, 1.0f, (acc[l] != 0.0f) & (x != 0.0f) ? 1.0f : 0.0f, acc[l]);
    case IR_EQ2: case IR_EQ3: case IR_EQ4: RED(op - IR_EQ2 + 2, 1.0f, (acc[l] != 0.0f) & (x == y) ? 1.0f : 0.0f, acc[l]);
    case IR_DDX:
        EACH { const float *a = S[0][c]; float *o = O[c]; float t[L];
               if (env->fragment) for (int l = 0; l < L; l++) t[l] = a[l | 1] - a[l & ~1]; else for (int l = 0; l < L; l++) t[l] = 0;
               for (int l = 0; l < L; l++) o[l] = t[l]; }
        break;
    case IR_DDY:
        EACH { const float *a = S[0][c]; float *o = O[c]; float t[L];
               if (env->fragment) for (int l = 0; l < L; l++) t[l] = (a[l | 2] - a[l & ~2]) * env->ddy_sign; else for (int l = 0; l < L; l++) t[l] = 0;
               for (int l = 0; l < L; l++) o[l] = t[l]; }
        break;
    case IR_LDA: {
        const float *ix = S[0][0];
        int cnt = q->imm2, st = q->imm3;
        for (int l = 0; l < L; l++) {
            int i = (int)ix[l];
            i = i < 0 ? 0 : i >= cnt ? cnt - 1 : i;
            const sw_reg *s = &R[q->imm + i * st];
            for (int c = 0; c < 4; c++) tmp[c][l] = s->r[c][l];
        }
        O = tmp; direct = 0;
        break;
    }
    case IR_LDU: {
        const float *ix = S[0][0];
        int cnt = q->imm2, st = q->imm3;
        for (int l = 0; l < L; l++) {
            int i = (int)ix[l];
            i = i < 0 ? 0 : i >= cnt ? cnt - 1 : i;
            const float *u = env->uniforms[q->imm + i * st];
            for (int c = 0; c < 4; c++) tmp[c][l] = u[c];
        }
        O = tmp; direct = 0;
        break;
    }
    case IR_STA: {
        const float *ix = S[0][0];
        int cnt = q->imm2, st = q->imm3;
        for (int l = 0; l < L; l++) {
            if (!exec[l]) continue;
            int i = (int)ix[l];
            if (i < 0 || i >= cnt) continue;
            sw_reg *d = &R[q->imm + i * st];
            for (int c = 0; c < 4; c++) if (wm & (1 << c)) d->r[c][l] = S[1][c][l];
        }
        return;
    }
    case IR_MATINV: case IR_MATDET: {
        int n = q->imm;
        float out[4][4][L];
        for (int l = 0; l < L; l++) {
            float m[16], inv[16];
            for (int cc = 0; cc < n; cc++) for (int r = 0; r < n; r++) m[cc * n + r] = R[q->src[0] + cc].r[r][l];
            float det;
            if (op == IR_MATDET && n == 3) { float m3[3][3]; for (int i = 0; i < 9; i++) m3[i / 3][i % 3] = m[i]; det = det3(m3); }
            else if (op == IR_MATDET && n == 2) det = m[0] * m[3] - m[2] * m[1];
            else det = sw_mat_inverse(m, inv, n);
            if (op == IR_MATDET) out[0][0][l] = det;
            else for (int cc = 0; cc < n; cc++) for (int r = 0; r < n; r++) out[cc][r][l] = inv[cc * n + r];
        }
        int nreg = op == IR_MATDET ? 1 : n, nrow = op == IR_MATDET ? 1 : n;
        for (int cc = 0; cc < nreg; cc++) for (int r = 0; r < nrow; r++) {
            float *o = R[q->dst + cc].r[r];
            u32 *oi = (u32 *)o; const u32 *ti = (const u32 *)out[cc][r];
            for (int l = 0; l < L; l++) oi[l] = (ti[l] & exec[l]) | (oi[l] & ~exec[l]);
        }
        return;
    }
    case IR_TEX: case IR_TXB: case IR_TXL: case IR_TXD: case IR_TXF: case IR_TXS: {
        int unit = (int)env->uniforms[q->imm][0];
        const float *co[4] = { S[0][0], S[0][1], S[0][2], S[0][3] };
        const float *d1[4] = { S[1][0], S[1][1], S[1][2], S[1][3] };
        const float *d2[4] = { S[2][0], S[2][1], S[2][2], S[2][3] };
        env->tex(env->tex_ctx, unit, op, q->imm2, co, d1, d2, tmp, env->fragment);
        O = tmp; direct = 0;
        break;
    }
    default: return;
    }
    if (!direct) {
        if (q->mod & MOD_SAT) EACH { float *t = tmp[c]; for (int l = 0; l < L; l++) t[l] = pgl_clampf(t[l], 0.0f, 1.0f); }
        if (full) { EACH { float *o = D->r[c]; const float *t = tmp[c]; for (int l = 0; l < L; l++) o[l] = t[l]; } }
        else EACH {
            u32 *oi = (u32 *)D->r[c]; const u32 *ti = (const u32 *)tmp[c];
            for (int l = 0; l < L; l++) oi[l] = (ti[l] & exec[l]) | (oi[l] & ~exec[l]);
        }
    }
}

/* the same for the JIT (sw_jit.c): instructions it does not compile in line; exec == NULL: all lanes */
void sw_ir_exec_inst(const ir_inst *q, sw_reg *R, sw_ir_env *env, const u32 *exec)
{
    static const u32 all[L] = { ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS, ALLBITS };
    exec_data(q, R, env, exec ? exec : all, exec == NULL);
}

void sw_ir_exec(const ir_prog *p, sw_reg *R, sw_ir_env *env)
{
    const ir_inst *code = p->code;
    u32 exec[L];
    frame stack[64];
    int sp = 0, full = 1;
    for (int l = 0; l < L; l++) { exec[l] = ALLBITS; env->kill[l] = 0; }

    for (int pc = 0; pc < p->ncode; pc++) {
        const ir_inst *q = &code[pc];
        int op = q->op;
        if (op >= IR_IF) {
            /* ---- control flow ---- */
            u32 lanes[L];
            switch (op) {
            case IR_IF: {
                frame *f = &stack[sp++];
                f->kind = IR_IF; f->endpc = q->imm;
                const float *cnd = R[q->src[0]].r[SWZ(q->swz[0], 0)];
                for (int l = 0; l < L; l++) { f->entry[l] = exec[l]; f->a[l] = exec[l] & (cnd[l] != 0.0f ? ALLBITS : 0); exec[l] = f->a[l]; }
                full = full && all_lanes(exec);
                if (!any_lane(exec)) pc = q->imm - 1;
                break;
            }
            case IR_ELSE: {
                frame *f = &stack[sp - 1];
                f->endpc = q->imm;
                for (int l = 0; l < L; l++) exec[l] = f->entry[l] & ~f->a[l];
                full = all_lanes(exec);
                if (!any_lane(exec)) pc = q->imm - 1;
                break;
            }
            case IR_ENDIF: {
                frame *f = &stack[--sp];
                for (int l = 0; l < L; l++) exec[l] = f->entry[l];
                full = all_lanes(exec);
                break;
            }
            case IR_LOOP: {
                if (!any_lane(exec)) { pc = q->imm; break; }
                frame *f = &stack[sp++];
                f->kind = IR_LOOP; f->endpc = q->imm2; f->iters = 0;
                for (int l = 0; l < L; l++) { f->entry[l] = exec[l]; f->a[l] = 0; f->cont[l] = 0; }
                break;
            }
            case IR_CONTJOIN: {
                frame *f = &stack[sp - 1];
                for (int l = 0; l < L; l++) { f->cont[l] = 0; exec[l] = f->entry[l] & ~f->a[l]; }
                full = all_lanes(exec);
                break;
            }
            case IR_ENDLOOP: {
                frame *f = &stack[sp - 1];
                for (int l = 0; l < L; l++) exec[l] = f->entry[l] & ~f->a[l];
                if (any_lane(exec) && ++f->iters < 65536) { full = all_lanes(exec); pc = q->imm; }
                else { for (int l = 0; l < L; l++) exec[l] = f->entry[l]; sp--; full = all_lanes(exec); }
                break;
            }
            case IR_FUNC: {
                frame *f = &stack[sp++];
                f->kind = IR_FUNC; f->endpc = q->imm;
                for (int l = 0; l < L; l++) { f->entry[l] = exec[l]; f->a[l] = 0; }
                break;
            }
            case IR_ENDFUNC: {
                frame *f = &stack[--sp];
                for (int l = 0; l < L; l++) exec[l] = f->entry[l];
                full = all_lanes(exec);
                break;
            }
            case IR_BRK: case IR_BRKIF: case IR_CONT: case IR_RET: case IR_KILL: case IR_KILLIF: {
                if (op == IR_BRKIF) { const float *cnd = R[q->src[0]].r[SWZ(q->swz[0], 0)]; for (int l = 0; l < L; l++) lanes[l] = exec[l] & (cnd[l] == 0.0f ? ALLBITS : 0); }
                else if (op == IR_KILLIF) { const float *cnd = R[q->src[0]].r[SWZ(q->swz[0], 0)]; for (int l = 0; l < L; l++) lanes[l] = exec[l] & (cnd[l] != 0.0f ? ALLBITS : 0); }
                else for (int l = 0; l < L; l++) lanes[l] = exec[l];
                if (!any_lane(lanes)) break;
                for (int l = 0; l < L; l++) exec[l] &= ~lanes[l];
                full = 0;
                int kill = op == IR_KILL || op == IR_KILLIF, ret = op == IR_RET, brk = op == IR_BRK || op == IR_BRKIF;
                if (kill) for (int l = 0; l < L; l++) env->kill[l] |= lanes[l];
                for (int i = sp - 1; i >= 0; i--) {
                    frame *f = &stack[i];
                    if (f->kind == IR_LOOP && !kill && !ret) {
                        u32 *dst = brk ? f->a : f->cont;
                        for (int l = 0; l < L; l++) dst[l] |= lanes[l];
                        break;
                    }
                    if (f->kind == IR_FUNC && ret) { for (int l = 0; l < L; l++) f->a[l] |= lanes[l]; break; }
                    for (int l = 0; l < L; l++) f->entry[l] &= ~lanes[l];
                }
                if (!any_lane(exec)) {
                    if (sp > 0) pc = stack[sp - 1].endpc - 1;       /* nothing left to do in this frame */
                    else if (kill || ret) pc = p->ncode;
                }
                break;
            }
            }
            continue;
        }
        exec_data(q, R, env, exec, full);
    }
}
