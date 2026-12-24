/*
 * sm3test.c - unit tests of the Direct3D 9 byte code translator
 * (win32/d3d9/sm3_ir.c) on the build host: shaders written in shader
 * assembly (tests/d3d/shaders/t_*.asm, assembled to shaders/gen/blobs.h)
 * are translated to IR, run through the interpreter on 16 lanes and
 * compared with the same computation written in C; the JIT (SSE2, AVX2)
 * must then agree with the interpreter bit for bit.
 */
#include "sw.h"
#include "sm3_ir.h"
#include "../shaders/gen/blobs.h"
#include <stdio.h>
#include <math.h>

#define L SW_LANES
static int fails, total;
static const char *cur;
#define CHECK(ok, ...) do { total++; if (!(ok)) { fails++; printf("FAIL sm3 %s: ", cur); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const sm3_layout lay = { 0, 256, 272, 288, 512, 528, 560, 544, 564, 565 };
#define NSLOT 600
static float U[NSLOT][4];
static float cv(int i, int j) { return 0.1f * (float)i + 0.01f * (float)j * (float)(i + 1) - 0.3f; }
static float pc(int i, int j) { return 0.2f + 0.05f * (float)i + 0.1f * (float)j; }

static void tex_stub(void *ctx, int unit, int op, int target, const float *const co[4], const float *const a1[4], const float *const a2[4], float out[4][L], int fragment)
{
    (void)ctx; (void)fragment;
    for (int l = 0; l < L; l++) {
        out[0][l] = co[0][l] * 0.5f + (float)unit;
        out[1][l] = co[1][l] - ((op == IR_TXB || op == IR_TXL) ? a1[0][l] : 0.0f);
        out[2][l] = (target & 15) == PGL_TEX_CUBE ? co[2][l] : 0.25f;
        out[3][l] = op == IR_TXD ? a1[0][l] + a2[1][l] : 1.0f;
    }
}
static void tex_ref(int unit, int op, int cube, const float *co, float a1x, float a2y, float *o)
{
    o[0] = co[0] * 0.5f + (float)unit; o[1] = co[1] - ((op == IR_TXB || op == IR_TXL) ? a1x : 0.0f); o[2] = cube ? co[2] : 0.25f; o[3] = op == IR_TXD ? a1x + a2y : 1.0f;
}

/* attribute n / varying slot n, component c, lane l */
static float vin(int n, int c, int l)
{
    float f = (float)l;
    switch (n * 4 + c) {
    case 0: return 0.1f * f - 0.7f; case 1: return 0.3f - 0.05f * f; case 2: return 0.2f + 0.01f * f; case 3: return 1.0f;       /* v0: position */
    case 4: return 0.12f * f - 0.6f; case 5: return 0.9f - 0.1f * f; case 6: return 0.3f; case 7: return 8.0f;                 /* v1: normal / colour */
    case 8: return 0.25f * f; case 9: return 0.07f * f - 0.2f; case 10: return 0.5f + 0.1f * f; case 11: return 2.0f + 0.5f * f; /* v2: texcoord */
    }
    return 0.01f * (float)(n * 4 + c) + 0.02f * f;
}
static float pin(int slot, int c, int l)
{
    float f = (float)l;
    if (slot == PGL_FIN_FRAGCOORD) return c == 0 ? 10.5f + (float)(l & 1) + (float)((l >> 2) & 1) * 2 : c == 1 ? 20.5f + (float)((l >> 1) & 1) + (float)((l >> 3) & 1) * 2 : c == 2 ? 0.25f + 0.03f * f : 1.0f;
    if (slot == PGL_FIN_FACING) return (l & 4) ? 1.0f : 0.0f;
    switch (slot) {
    case SM3_V_COLOR0: return c == 3 ? 0.25f + 0.04f * f : 0.1f + 0.05f * f + 0.1f * (float)c;
    case SM3_V_COLOR0 + 1: return c == 3 ? 0.9f - 0.05f * f : 0.5f;
    case SM3_V_TEX0: return c == 0 ? 0.08f * f + 0.01f * (float)(l * l) : c == 1 ? 0.6f - 0.07f * f : c == 2 ? 0.3f : 0.5f + 0.1f * f;
    case SM3_V_TEX0 + 1: return c == 0 ? 1.3f - 0.1f * f : c == 1 ? 0.05f * f - 0.3f : c == 2 ? 0.7f : 2.0f;
    case SM3_V_NORMAL0: return 0.01f * f * (float)(c + 1);
    }
    return 0.5f;
}

typedef struct { sm3_shader sh; sw_reg *R; sw_ir_env env; int ok; } run;

static void run_shader(run *r, const unsigned int *blob, const sm3_options *opt)
{
    char err[200];
    memset(r, 0, sizeof *r);
    r->ok = sm3_translate(blob, 0, &lay, opt, &r->sh, err, sizeof err);
    CHECK(r->ok, "does not translate: %s", err);
    if (!r->ok) return;
    const ir_prog *p = &r->sh.ir;
    size_t n = sizeof(sw_reg) * (size_t)(p->nregs + 1);
    sw_reg *init = pgl_aligned_alloc(n);
    r->R = pgl_aligned_alloc(n);
    sw_ir_load(p, init, (const float (*)[4])U);
    if (!r->sh.is_ps) { for (int i = 0; i < 16; i++) for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) init[i].r[c][l] = vin(i, c, l); }
    else for (int i = 0; i < r->sh.nps_in; i++) for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) init[r->sh.ps_in[i].reg].r[c][l] = pin(r->sh.ps_in[i].src, c, l);
    memset(&r->env, 0, sizeof r->env);
    r->env.uniforms = (const float (*)[4])U; r->env.fragment = r->sh.is_ps; r->env.ddy_sign = 1; r->env.tex = tex_stub;
    memcpy(r->R, init, n);
    sw_ir_exec(p, r->R, &r->env);
    for (int mode = SW_JIT_SSE2; mode <= sw_jit_cpu(); mode++) {
        sw_jit *j = sw_jit_compile(p, mode == SW_JIT_AVX2);
        sw_reg *Rj = pgl_aligned_alloc(n);
        memcpy(Rj, init, n);
        sw_ir_env ej = r->env;
        if (j) sw_jit_run(j, Rj, &ej);
        int a = 0, b = 0, c = 0;
        CHECK(j && sw_regs_equal(r->R, Rj, p->nregs, &a, &b, &c) && !memcmp(ej.kill, r->env.kill, sizeof ej.kill), "the %s JIT %s (r%d.%c lane %d)",
              mode == SW_JIT_AVX2 ? "AVX2" : "SSE2", j ? "differs from the interpreter" : "did not compile", a, "xyzw"[b], c);
        sw_jit_free(j); pgl_aligned_free(Rj);
    }
    pgl_aligned_free(init);
}
static void done(run *r) { if (r->ok) { sm3_free(&r->sh); pgl_aligned_free(r->R); } }

static int close_to(float a, float b) { return fabsf(a - b) <= 2e-4f * (1.0f + fabsf(b)) || (a != a && b != b); }
/* register reg must hold want[lane][4] in the components of mask */
static int skip_lane[L];             /* lanes a test expects to be discarded: their outputs are not written */
static void expect(run *r, int reg, const char *what, float want[L][4], int mask)
{
    if (!r->ok) return;
    if (reg < 0) { CHECK(0, "%s is not written", what); return; }
    for (int l = 0; l < L; l++) for (int c = 0; c < 4; c++) if ((mask & (1 << c)) && !skip_lane[l]) {
        float g = r->R[reg].r[c][l];
        if (!close_to(g, want[l][c])) { CHECK(0, "%s.%c lane %d: got %g, expected %g", what, "xyzw"[c], l, g, want[l][c]); return; }
    }
    CHECK(1, " ");
}
#define FOR_L for (int l = 0; l < L; l++)
static float sat(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }
static float dot4c(int l, int row) { float s = 0; for (int k = 0; k < 4; k++) s += vin(0, k, l) * cv(row, k); return s; }

static void test_vs11(void)
{
    run r; float w[L][4];
    cur = "vs_1_1 (m4x4, def, colour clamp, a0, oFog, oPts)";
    run_shader(&r, t_vs11, NULL);
    CHECK(r.ok && r.sh.major == 1 && !r.sh.is_ps && r.sh.nin == 3 && r.sh.in[0].usage == SM3_U_POSITION && r.sh.in[1].usage == SM3_U_COLOR && r.sh.in[2].usage == SM3_U_TEXCOORD, "version / input semantics");
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = dot4c(l, k);
    expect(&r, r.sh.pos_reg, "oPos", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = sat(2 * vin(1, k, l));
    expect(&r, r.sh.out[SM3_V_COLOR0], "oD0", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = vin(2, k, l) * 0.5f - 1.0f;
    expect(&r, r.sh.out[SM3_V_TEX0], "oT0", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = cv(4 + (int)floorf(vin(2, 0, l)), k);
    expect(&r, r.sh.out[SM3_V_TEX0 + 1], "oT1 = c[a0.x + 4]", w, 15);
    FOR_L w[l][0] = vin(1, 0, l);
    expect(&r, r.sh.out[SM3_V_FOG], "oFog", w, 1);
    FOR_L w[l][0] = 3.0f;
    expect(&r, r.sh.psize_reg, "oPts", w, 1);
    done(&r);
}

static void test_vs20_math(void)
{
    run r; float w[L][4];
    cur = "vs_2_0 (lit, dst, nrm, crs, frc, exp, log, pow, sgn, abs, min, max, slt, sge, rsq, rcp, lrp, mad, sub)";
    run_shader(&r, t_vs20_math, NULL);
    #define V(n, c) vin(n, c, l)
    FOR_L { float x = V(1, 0), y = V(1, 1), p = V(1, 3); w[l][0] = 1; w[l][1] = x > 0 ? x : 0; w[l][2] = (x > 0 && y > 0) ? powf(y, p) : 0; w[l][3] = 1; }
    expect(&r, r.sh.out[SM3_V_TEX0], "lit", w, 15);
    FOR_L { w[l][0] = 1; w[l][1] = V(0, 1) * V(2, 1); w[l][2] = V(0, 2); w[l][3] = V(2, 3); }
    expect(&r, r.sh.out[SM3_V_TEX0 + 1], "dst", w, 15);
    FOR_L { float q = 1.0f / sqrtf(V(1, 0) * V(1, 0) + V(1, 1) * V(1, 1) + V(1, 2) * V(1, 2)); for (int k = 0; k < 4; k++) w[l][k] = V(1, k) * q; }
    expect(&r, r.sh.out[SM3_V_TEX0 + 2], "nrm", w, 15);
    FOR_L { w[l][0] = V(1, 1) * V(2, 2) - V(1, 2) * V(2, 1); w[l][1] = V(1, 2) * V(2, 0) - V(1, 0) * V(2, 2); w[l][2] = V(1, 0) * V(2, 1) - V(1, 1) * V(2, 0); w[l][3] = 1; }
    expect(&r, r.sh.out[SM3_V_TEX0 + 3], "crs", w, 15);
    FOR_L { w[l][0] = V(2, 0) - floorf(V(2, 0)); w[l][1] = exp2f(V(2, 1)); w[l][2] = log2f(fabsf(V(2, 2))); w[l][3] = powf(fabsf(V(2, 0)), 2.0f); }
    expect(&r, r.sh.out[SM3_V_TEX0 + 4], "frc / exp / log / pow", w, 15);
    FOR_L for (int k = 0; k < 4; k++) { float x = V(0, k); w[l][k] = (float)((x > 0) - (x < 0)) + fabsf(x); }
    expect(&r, r.sh.out[SM3_V_TEX0 + 5], "sgn + abs", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = k < 2 ? fminf(V(0, k), V(2, k)) : fmaxf(V(0, k), V(2, k));
    expect(&r, r.sh.out[SM3_V_TEX0 + 6], "min / max", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = k < 2 ? (float)(V(0, k) < V(2, k)) : (float)(V(0, k) >= V(2, k));
    expect(&r, r.sh.out[SM3_V_COLOR0], "slt / sge", w, 15);
    FOR_L { w[l][0] = 1.0f / sqrtf(fabsf(V(2, 2))) - 0.125f; w[l][1] = 1.0f / V(2, 3) - 0.125f; w[l][2] = 0.25f * (V(0, 0) - V(2, 0)) + V(2, 0) - 0.125f; w[l][3] = V(0, 0) * 4.0f + 0.5f - 0.125f; }
    expect(&r, r.sh.out[SM3_V_TEX0 + 7], "rsq / rcp / lrp / mad / sub", w, 15);
    FOR_L { w[l][0] = 1; w[l][1] = 0; w[l][2] = 1; w[l][3] = 0; }
    expect(&r, r.sh.out[SM3_V_COLOR0 + 1], "swizzled constant", w, 15);
    #undef V
    done(&r);
}

static void test_vs20_flow(void)
{
    run r; float w[L][4];
    cur = "vs_2_x (loop aL with c[aL + n], rep, break, if b, if_lt, call, callnz)";
    run_shader(&r, t_vs20_flow, NULL);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = cv(4, k) + cv(5, k) + cv(6, k) + cv(7, k);
    expect(&r, r.sh.out[SM3_V_TEX0], "loop aL, i0", w, 15);
    FOR_L { float x = 0, y = 0; for (int i = 0; i < 3; i++) { x += vin(1, 0, l); if (x > 3.0f) break; y += 1; } w[l][0] = x; w[l][1] = y; w[l][2] = w[l][3] = 0; }
    expect(&r, r.sh.out[SM3_V_TEX0 + 1], "rep / break", w, 15);
    FOR_L { float v = 1.0f; w[l][0] = v + (vin(1, 1, l) < 0.5f ? 3.0f : 0.0f); w[l][1] = v + vin(1, 0, l); w[l][2] = v * 3.0f; w[l][3] = v; }
    expect(&r, r.sh.out[SM3_V_TEX0 + 2], "if / call / callnz", w, 15);
    done(&r);
}

static void test_vs30(void)
{
    run r; float w[L][4];
    cur = "vs_3_0 (output semantics, sincos, texldl, mova)";
    run_shader(&r, t_vs30, NULL);
    CHECK(r.ok && r.sh.major == 3 && (r.sh.samp_used & 1) && r.sh.samp_target[0] == PGL_TEX_2D, "version / sampler declaration");
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = dot4c(l, k);
    expect(&r, r.sh.pos_reg, "o0 (position)", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = 2 * vin(1, k, l);
    expect(&r, r.sh.out[SM3_V_COLOR0], "colour 0 (not clamped)", w, 15);
    FOR_L { w[l][0] = cosf(vin(2, 0, l)); w[l][1] = sinf(vin(2, 0, l)); w[l][2] = 0; w[l][3] = 1; }
    expect(&r, r.sh.out[SM3_V_TEX0], "sincos", w, 15);
    FOR_L { float co[4] = { vin(2, 0, l), vin(2, 1, l), vin(2, 2, l), 0 }; tex_ref(16, IR_TXL, 0, co, 0, 0, w[l]); }
    expect(&r, r.sh.out[SM3_V_TEX0 + 3], "texldl", w, 15);
    FOR_L for (int k = 0; k < 4; k++) w[l][k] = cv(4 + (int)floorf(vin(2, 1, l) + 0.5f), k);
    expect(&r, r.sh.out[SM3_V_NORMAL0], "c[a0.x + 4] after mova", w, 15);
    FOR_L w[l][0] = vin(2, 0, l);
    expect(&r, r.sh.out[SM3_V_FOG], "fog", w, 1);
    FOR_L w[l][0] = 2;
    expect(&r, r.sh.psize_reg, "psize", w, 1);
    done(&r);
}

static void ps11_ref(int l, float *o)
{
    float t0[4], co[4], t1[4], r0[4], r1[4];
    for (int k = 0; k < 4; k++) co[k] = pin(SM3_V_TEX0, k, l);
    tex_ref(0, IR_TEX, 0, co, 0, 0, t0);
    for (int k = 0; k < 3; k++) t1[k] = sat(pin(SM3_V_TEX0 + 1, k, l));
    t1[3] = 1;
    for (int k = 0; k < 4; k++) { r0[k] = t0[k] * pin(SM3_V_COLOR0, k, l); r1[k] = sat(r0[k] + t1[k] - 0.5f); }
    static const float c2[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    float a = pin(SM3_V_COLOR0 + 1, 3, l);
    for (int k = 0; k < 3; k++) { float v = r1[k] * c2[k] * 2.0f; o[k] = a * (v - pc(0, k)) + pc(0, k); }
    o[3] = 1 - a;
}
static void test_ps11(void)
{
    run r; float w[L][4];
    cur = "ps_1_1 (tex, texcoord, _bias, 1 - x, _x2, _sat, lrp)";
    run_shader(&r, t_ps11, NULL);
    FOR_L ps11_ref(l, w[l]);
    expect(&r, r.sh.color_reg[0], "r0", w, 15);
    done(&r);
    /* the same with fog: vertex fog factor, then table fog from the depth */
    sm3_options o = { SM3_FOG_VERTEX, 0 };
    cur = "ps_1_1 + vertex fog after the shader";
    run_shader(&r, t_ps11, &o);
    FOR_L { ps11_ref(l, w[l]); float f = sat(pin(SM3_V_FOG, 0, l)); for (int k = 0; k < 3; k++) w[l][k] = f * (w[l][k] - U[lay.fog_color][k]) + U[lay.fog_color][k]; }
    expect(&r, r.sh.color_reg[0], "fogged colour", w, 15);
    done(&r);
    o.fog = SM3_FOG_LINEAR;
    cur = "ps_1_1 + linear table fog";
    run_shader(&r, t_ps11, &o);
    FOR_L { ps11_ref(l, w[l]); float z = pin(PGL_FIN_FRAGCOORD, 2, l), f = sat((U[lay.fog_params][1] - z) * U[lay.fog_params][3]); for (int k = 0; k < 3; k++) w[l][k] = f * (w[l][k] - U[lay.fog_color][k]) + U[lay.fog_color][k]; }
    expect(&r, r.sh.color_reg[0], "fogged colour", w, 15);
    done(&r);
    o.fog = SM3_FOG_EXP2;
    cur = "ps_1_1 + exp2 table fog";
    run_shader(&r, t_ps11, &o);
    FOR_L { ps11_ref(l, w[l]); float z = pin(PGL_FIN_FRAGCOORD, 2, l) * U[lay.fog_params][2], f = sat(expf(-z * z)); for (int k = 0; k < 3; k++) w[l][k] = f * (w[l][k] - U[lay.fog_color][k]) + U[lay.fog_color][k]; }
    expect(&r, r.sh.color_reg[0], "fogged colour", w, 15);
    done(&r);
}

static void test_ps14(void)
{
    run r; float w[L][4];
    cur = "ps_1_4 (texld, texcrd, cmp, cnd, _bx2, _d2)";
    run_shader(&r, t_ps14, NULL);
    static const float c2[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    FOR_L {
        float co[4], r0[4], r1[4];
        for (int k = 0; k < 4; k++) co[k] = pin(SM3_V_TEX0, k, l);
        tex_ref(0, IR_TEX, 0, co, 0, 0, r0);
        for (int k = 0; k < 3; k++) r1[k] = pin(SM3_V_TEX0 + 1, k, l);
        r1[3] = 1;
        for (int k = 0; k < 4; k++) { float r2 = (2 * r1[k] - 1 >= 0) ? r0[k] : c2[k], r3 = r1[k] > 0.5f ? pin(SM3_V_COLOR0, k, l) : pc(1, k); w[l][k] = (r2 + r3) * 0.5f; }
    }
    expect(&r, r.sh.color_reg[0], "r0", w, 15);
    done(&r);
}

static void test_ps20(void)
{
    run r; float w[L][4], w1[L][4];
    int killed[L];
    cur = "ps_2_0 (texld, texldp, texldb on a cube sampler, dp2add, cmp, texkill, oC1)";
    run_shader(&r, t_ps20, NULL);
    CHECK(r.ok && r.sh.samp_target[0] == PGL_TEX_2D && r.sh.samp_target[1] == PGL_TEX_CUBE && r.sh.samp_used == 3, "sampler declarations");
    FOR_L {
        float t0[4] = { 0 }, t1[4] = { 0 }, r0[4], r1[4], r2[4], pj[4] = { 0 };
        for (int k = 0; k < 4; k++) { t0[k] = pin(SM3_V_TEX0, k, l); t1[k] = pin(SM3_V_TEX0 + 1, k, l); pj[k] = t1[k] / t1[3]; }
        tex_ref(0, IR_TEX, 0, t0, 0, 0, r0);
        tex_ref(0, IR_TEX, 0, pj, 0, 0, r1);
        tex_ref(1, IR_TXB, 1, t1, t1[3], 0, r2);
        float r3 = t0[0] * t1[0] + t0[1] * t1[1] + 0.5f;
        killed[l] = 0;
        for (int k = 0; k < 4; k++) {
            if (t0[k] - 0.25f < 0) killed[l] = 1;
            w[l][k] = r3 * pin(SM3_V_COLOR0, k, l) + (t0[k] >= 0 ? r0[k] : r1[k]) + r2[k];
            w1[l][k] = r3;
        }
    }
    memcpy(skip_lane, killed, sizeof skip_lane);
    expect(&r, r.sh.color_reg[0], "oC0", w, 15);
    expect(&r, r.sh.color_reg[1], "oC1", w1, 15);
    memset(skip_lane, 0, sizeof skip_lane);
    int same = 1, any = 0;
    FOR_L { if (r.ok && (r.env.kill[l] != 0) != killed[l]) same = 0; any |= killed[l]; }
    CHECK(same && any, "texkill discards the lanes with a negative component");
    done(&r);
}

static void test_ps30(void)
{
    run r; float w[L][4], w1[L][4];
    cur = "ps_3_0 (input semantics, rep / break, dsx / dsy, texldl, texldd, vPos, vFace, oC1, oDepth)";
    run_shader(&r, t_ps30, NULL);
    FOR_L {
        float v0[4] = { 0 }, v0x[4] = { 0 }, v0y[4] = { 0 }, r0x = 0, r0y = 0, r1[4], r3[4], r4[4];
        for (int k = 0; k < 4; k++) { v0[k] = pin(SM3_V_TEX0, k, l); v0x[k] = pin(SM3_V_TEX0, k, l | 1) - pin(SM3_V_TEX0, k, l & ~1); v0y[k] = pin(SM3_V_TEX0, k, l | 2) - pin(SM3_V_TEX0, k, l & ~2); }
        for (int i = 0; i < 4; i++) { r0x += v0[0]; if (r0x >= 1.0f) break; r0y += 0.125f; }
        r1[0] = v0x[0]; r1[1] = v0x[1]; r1[2] = v0y[2]; r1[3] = v0y[3];
        tex_ref(2, IR_TXL, 0, v0, v0[3], 0, r3);
        tex_ref(2, IR_TXD, 0, v0, r1[0], r1[3], r4);
        float r5[4] = { (pin(PGL_FIN_FRAGCOORD, 0, l) - 0.5f) * 0.125f, (pin(PGL_FIN_FRAGCOORD, 1, l) - 0.5f) * 0.125f, pin(PGL_FIN_FACING, 0, l) * 2 - 1, 1 };
        float r0[4] = { r0x, r0y, 0, 0 };
        for (int k = 0; k < 4; k++) { w[l][k] = r5[k] * pin(SM3_V_COLOR0, k, l) + r3[k] + r4[k] + pin(SM3_V_NORMAL0, k, l) + r0[k]; w1[l][k] = r1[k] * 0.5f; }
    }
    expect(&r, r.sh.color_reg[0], "oC0", w, 15);
    expect(&r, r.sh.color_reg[1], "oC1", w1, 15);
    FOR_L w[l][0] = 0.5f;
    expect(&r, r.sh.depth_reg, "oDepth", w, 1);
    CHECK(r.ok && r.sh.ir.writes_depth && r.sh.ir.uses_ddx, "the program is marked as writing depth and using derivatives");
    done(&r);
}

static void test_errors(void)
{
    sm3_shader sh; char err[160];
    cur = "errors";
    static const unsigned int not_a_shader[] = { 0x12345678, 0x0000FFFF };
    CHECK(!sm3_translate(not_a_shader, 2, &lay, NULL, &sh, err, sizeof err) && strstr(err, "not Direct3D 9"), "a wrong version token is refused (%s)", err);
    /* ps_1_1 with texbem t1, t0: an instruction we do not translate */
    static const unsigned int bem[] = { 0xFFFF0101, 0x00000042, 0xB00F0000, 0x00000043, 0xB00F0001, 0xB0E40000, 0x0000FFFF };
    CHECK(!sm3_translate(bem, 0, &lay, NULL, &sh, err, sizeof err) && strstr(err, "not supported"), "texbem is reported as unsupported (%s)", err);
    static const unsigned int no_end[] = { 0xFFFE0200, 0x02000001, 0xC00F0000, 0x90E40000 };
    CHECK(!sm3_translate(no_end, 4, &lay, NULL, &sh, err, sizeof err), "byte code without an end token is refused");
    CHECK(sm3_length(t_vs11, 0) == (int)(sizeof t_vs11 / 4) && sm3_length(t_ps30, 0) == (int)(sizeof t_ps30 / 4) && sm3_length(no_end, 4) == 0, "sm3_length finds the end token");
}

int main(void)
{
    for (int i = 0; i < 32; i++) for (int j = 0; j < 4; j++) { U[lay.vs_c + i][j] = cv(i, j); U[lay.ps_c + i][j] = pc(i, j); }
    float i0[4] = { 4, 2, 1, 0 };
    memcpy(U[lay.vs_i], i0, sizeof i0);
    U[lay.vs_b][0] = 1;
    for (int i = 0; i < 16; i++) U[lay.ps_samp + i][0] = (float)i;
    for (int i = 0; i < 4; i++) U[lay.vs_samp + i][0] = (float)(16 + i);
    float fc[4] = { 0.5f, 0.6f, 0.7f, 1 }, fp[4] = { 0.1f, 0.9f, 1.5f, 1.0f / 0.8f };
    memcpy(U[lay.fog_color], fc, sizeof fc); memcpy(U[lay.fog_params], fp, sizeof fp);
    test_vs11(); test_vs20_math(); test_vs20_flow(); test_vs30();
    test_ps11(); test_ps14(); test_ps20(); test_ps30();
    test_errors();
    printf("%s d3d9 shader translator (SM1-SM3 -> IR, interpreter and JIT): %d of %d checks passed\n", fails ? "FAIL" : "PASS", total - fails, total);
    return fails ? 1 : 0;
}
