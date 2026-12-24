/*
 * dxbctest.c - unit tests of the Direct3D 10/11 byte code translator
 * (win32/d3d11/dxbc_ir.c) on the build host: shaders compiled from HLSL
 * (tests/d3d/shaders/t11_*.hlsl -> shaders/gen/blobs.h, vs_4_0 / ps_4_0 and
 * vs_5_0 / ps_5_0) and small hand-assembled programs for the opcodes the
 * HLSL does not reach are translated to IR, run through the interpreter on
 * 16 lanes and compared with the same computation in C; the JIT (SSE2,
 * AVX2) must agree with the interpreter bit for bit.
 */
#include "sw.h"
#include "dxbc_ir.h"
#include "../shaders/gen/blobs.h"
#include <stdio.h>
#include <math.h>

#define L SW_LANES
static int fails, total;
static const char *cur;
#define CHECK(ok, ...) do { total++; if (!(ok)) { fails++; printf("FAIL dxbc %s: ", cur); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define NSLOT 256
static float U[NSLOT][4];

static void tex_stub(void *ctx, int unit, int op, int target, const float *const co[4], const float *const a1[4], const float *const a2[4], float out[4][L], int fragment)
{
    (void)ctx; (void)fragment; (void)a2;
    for (int l = 0; l < L; l++) {
        if (op == IR_TXF) { out[0][l] = (float)(s32)f2u(co[0][l]); out[1][l] = (float)(s32)f2u(co[1][l]); out[2][l] = (float)(s32)f2u(a1[0][l]); out[3][l] = (float)unit; continue; }
        if (op == IR_TXS) { out[0][l] = u2f(64u >> f2u(co[0][l])); out[1][l] = u2f(32u >> f2u(co[0][l])); out[2][l] = u2f(1); out[3][l] = u2f(7); continue; }
        if (target & PGL_TEX_SHADOW) { out[0][l] = out[1][l] = out[2][l] = co[2][l]; out[3][l] = 1.0f; continue; }     /* a shadow lookup: the reference value */
        out[0][l] = co[0][l] * 0.5f + (float)unit;
        out[1][l] = co[1][l] - ((op == IR_TXB || op == IR_TXL) ? a1[0][l] : 0.0f);
        out[2][l] = 0.25f;
        out[3][l] = 1.0f;
    }
}
static float vin(int n, int c, int l)
{
    float f = (float)l;
    switch (n * 4 + c) {
    case 0: return 0.1f * f - 0.7f; case 1: return 0.3f - 0.05f * f; case 2: return 0.2f + 0.01f * f; case 3: return 1.0f;
    case 4: return 0.05f * f; case 5: return 0.9f - 0.1f * f; case 6: return 0.1f + 0.02f * f; case 7: return 0.25f * f;
    case 8: return 0.25f * f; case 9: return 0.07f * f - 0.2f; case 10: return 0.5f; case 11: return 2.0f;
    case 12: return 0.3f * f; case 13: return 2.0f - 0.2f * f; case 14: return 0.11f * f; case 15: return 0.0f;
    }
    return 0.01f * (float)(n * 4 + c) + 0.02f * f;
}
static float fragcoord(int c, int l) { return c == 0 ? 10.5f + (float)(l & 1) + (float)((l >> 2) & 1) * 2 : c == 1 ? 20.5f + (float)((l >> 1) & 1) + (float)((l >> 3) & 1) * 2 : c == 2 ? 0.25f + 0.03f * (float)l : 0.5f; }

typedef struct { dxbc_shader sh; sw_reg *R; sw_ir_env env; int ok; } run;
static void run_shader(run *r, const void *blob, size_t size, int vid_base)
{
    char err[200];
    memset(r, 0, sizeof *r);
    r->ok = dxbc_translate(blob, size, 8, &r->sh, err, sizeof err);
    CHECK(r->ok, "does not translate: %s", err);
    if (!r->ok) return;
    const ir_prog *p = &r->sh.ir;
    size_t n = sizeof(sw_reg) * (size_t)(p->nregs + 1);
    sw_reg *init = pgl_aligned_alloc(n);
    r->R = pgl_aligned_alloc(n);
    for (int i = 0; i < r->sh.npairs; i++) U[r->sh.pair[i].slot][0] = (float)(10 * r->sh.pair[i].tex + (r->sh.pair[i].samp == 255 ? 9 : r->sh.pair[i].samp));
    sw_ir_load(p, init, (const float (*)[4])U);
    if (r->sh.type == DXBC_VERTEX) {
        for (int i = 0; i < r->sh.nin; i++) for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) {
            int s = r->sh.in[i].src;
            init[r->sh.in[i].reg].r[c][l] = s == PGL_ATTR_VERTEXID ? (float)(vid_base + l) : s == PGL_ATTR_INSTANCEID ? (float)(l / 4) : vin(s, c, l);
        }
    } else for (int i = 0; i < r->sh.nps_in; i++) for (int c = 0; c < 4; c++) for (int l = 0; l < L; l++) {
        int s = r->sh.ps_in[i].src;
        init[r->sh.ps_in[i].reg].r[c][l] = s == PGL_FIN_FRAGCOORD ? fragcoord(c, l) : s == PGL_FIN_FACING ? (float)((l >> 2) & 1) : vin(s, c, l);
    }
    memset(&r->env, 0, sizeof r->env);
    r->env.uniforms = (const float (*)[4])U; r->env.fragment = r->sh.type == DXBC_PIXEL; r->env.ddy_sign = 1; r->env.tex = tex_stub;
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
static void done(run *r) { if (r->ok) { dxbc_free(&r->sh); pgl_aligned_free(r->R); } }
static int close_to(float a, float b) { return fabsf(a - b) <= 2e-4f * (1.0f + fabsf(b)); }
static int skip_lane[L];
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
static int out_reg(run *r, const char *sem, int index)
{
    for (int i = 0; i < r->sh.nosgn; i++) if (!strcmp(r->sh.osgn[i].name, sem) && r->sh.osgn[i].index == index) return r->sh.out[r->sh.osgn[i].reg];
    return -1;
}
static int in_register(run *r, const char *sem, int index)
{
    for (int i = 0; i < r->sh.nisgn; i++) if (!strcmp(r->sh.isgn[i].name, sem) && r->sh.isgn[i].index == index) return r->sh.isgn[i].reg;
    return -1;
}
#define FOR_L for (int l = 0; l < L; l++)
static float sat(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

static void test_vs(const unsigned int *blob, size_t size, const char *name)
{
    run r; float w[L][4];
    cur = name;
    for (int i = 0; i < NSLOT; i++) for (int c = 0; c < 4; c++) U[i][c] = 0.02f * (float)i + 0.1f * (float)c - 0.4f;
    run_shader(&r, blob, size, 3);
    if (!r.ok) return;
    CHECK(r.sh.type == DXBC_VERTEX && r.sh.cb[0].size == 5 && r.sh.cb[2].size == 5 && r.sh.nslots == 10 && r.sh.nisgn == 4 && r.sh.nosgn == 4,
          "declarations: type %d, cb0[%d], cb2[%d], %d slots, %d inputs, %d outputs", r.sh.type, r.sh.cb[0].size, r.sh.cb[2].size, r.sh.nslots, r.sh.nisgn, r.sh.nosgn);
    int vp = in_register(&r, "POSITION", 0), vc = in_register(&r, "COLOR", 0), vt = in_register(&r, "TEXCOORD", 0);
    CHECK(vp >= 0 && vc >= 0 && vt >= 0 && in_register(&r, "SV_VertexID", 0) >= 0, "the input signature names POSITION, COLOR, TEXCOORD, SV_VertexID");
    const float (*cb0)[4] = (const float (*)[4])U[8 + r.sh.cb[0].base], (*cb2)[4] = (const float (*)[4])U[8 + r.sh.cb[2].base];
    FOR_L for (int j = 0; j < 4; j++) w[l][j] = vin(vp, 0, l) * cb0[j][0] + vin(vp, 1, l) * cb0[j][1] + vin(vp, 2, l) * cb0[j][2] + cb0[j][3] + cb0[4][j];
    expect(&r, r.sh.pos_reg, "SV_Position = mul(float4(pos, 1), mvp) + offset", w, 15);
    FOR_L for (int j = 0; j < 4; j++) w[l][j] = vin(vc, j, l) * cb2[0][j] + cb2[1 + ((3 + l) & 3)][j];
    expect(&r, out_reg(&r, "COLOR", 0), "col * scale + table[SV_VertexID & 3]", w, 15);
    FOR_L for (int j = 0; j < 2; j++) w[l][j] = vin(vt, j, l) * 2 - 1;
    expect(&r, out_reg(&r, "TEXCOORD", 0), "uv * 2 - 1", w, 3);
    FOR_L { w[l][0] = (float)(3 + l); w[l][1] = (float)(3 + l) * 0.5f; w[l][2] = sqrtf(fabsf(vin(vp, 0, l))); }
    expect(&r, out_reg(&r, "TEXCOORD", 1), "(float)SV_VertexID, sqrt(abs())", w, 7);
    done(&r);
}

static void test_ps(const unsigned int *blob, size_t size, const char *name)
{
    run r; float w[L][4];
    int killed[L], any = 0, same = 1;
    cur = name;
    for (int i = 0; i < NSLOT; i++) for (int c = 0; c < 4; c++) U[i][c] = 0.02f * (float)i + 0.1f * (float)c + 0.3f;
    /* cb1[1] = (int count = 3, float threshold = 0.45, pad): slot_base 8, cb1 is the only buffer */
    s32 count = 3; float thr = 0.45f;
    memcpy(&U[9][0], &count, 4); U[9][1] = thr;
    run_shader(&r, blob, size, 0);
    if (!r.ok) return;
    CHECK(r.sh.type == DXBC_PIXEL && r.sh.cb[1].size == 2 && r.sh.npairs == 2 && r.sh.pair[0].tex == 0 && r.sh.pair[0].samp == 0 && r.sh.pair[1].tex == 3 && r.sh.pair[1].samp == 2 && r.sh.nslots == 4,
          "declarations: cb1[%d], %d texture / sampler pairs, %d slots", r.sh.cb[1].size, r.sh.npairs, r.sh.nslots);
    /* the pixel shader's inputs are the vertex shader's output registers: o1 colour, o2 uv, o3 extra */
    const float *tint = U[8];
    FOR_L {
        float col[4], uv[2], ex[3], a[4], b[4];
        for (int k = 0; k < 4; k++) col[k] = vin(1, k, l);
        uv[0] = vin(2, 0, l); uv[1] = vin(2, 1, l);
        for (int k = 0; k < 3; k++) ex[k] = vin(3, k, l);
        a[0] = uv[0] * 0.5f + 0.0f; a[1] = uv[1]; a[2] = 0.25f; a[3] = 1;                      /* unit 10 * 0 + 0 */
        b[0] = uv[0] * 0.5f * 0.5f + 32.0f; b[1] = uv[1] * 0.5f - 2.0f; b[2] = 0.25f; b[3] = 1;   /* unit 10 * 3 + 2, lod 2 */
        float acc = 0;
        for (int k = 0; k < count; k++) { acc += col[0]; if (acc > 1.0f) break; }
        float m[3] = { fminf(ex[0], ex[1]), fmaxf(ex[0], ex[1]), ex[2] * 3 - floorf(ex[2] * 3) };
        float sel = col[1] > thr ? a[0] : b[1];
        killed[l] = col[2] < 0.2f;
        any |= killed[l];
        w[l][0] = m[0] * tint[0] + sel; w[l][1] = m[1] * tint[1] + floorf(ex[1] * 4); w[l][2] = m[2] * tint[2] + exp2f(col[3]); w[l][3] = acc * tint[3] + log2f(col[3] + 1);
        w[l][0] += fragcoord(0, l) * 0.01f; w[l][1] += fragcoord(1, l) * 0.01f;
        w[l][2] += sat(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) + 1.0f / sqrtf(col[3] + 1);
    }
    memcpy(skip_lane, killed, sizeof killed);
    expect(&r, r.sh.color_reg[0], "SV_Target", w, 15);
    memset(skip_lane, 0, sizeof skip_lane);
    FOR_L if ((r.env.kill[l] != 0) != killed[l]) same = 0;
    CHECK(same && any, "discard removes the lanes with col.z < 0.2");
    done(&r);
}

/* ---- hand-assembled byte code ---- */
#define OPC(op, len) ((u32)(op) | ((u32)(len) << 24))
#define DST(type, idx, mask) (2u | ((u32)(mask) << 4) | ((u32)(type) << 12) | (1u << 20)), (u32)(idx)
#define SRC(type, idx, swz) (2u | (1u << 2) | ((u32)(swz) << 4) | ((u32)(type) << 12) | (1u << 20)), (u32)(idx)
#define SRC1(type, idx, comp) (2u | (2u << 2) | ((u32)(comp) << 4) | ((u32)(type) << 12) | (1u << 20)), (u32)(idx)
#define IMM4(a, b, c, d) 0x00004002u, (u32)(a), (u32)(b), (u32)(c), (u32)(d)
#define IMM1(a) 0x00004001u, (u32)(a)
#define R 0
#define V 1
#define O_ 2
static size_t make_blob(u32 *out, int type, int major, const u32 *code, int n)
{
    /* "DXBC", checksum, 1, size, 1 chunk, offset; "SHDR", size, version, length, code */
    u32 *p = out;
    memcpy(p, "DXBC", 4); p++;
    for (int i = 0; i < 4; i++) *p++ = 0;
    *p++ = 1;
    u32 total = (u32)(36 + 8 + 8 + n * 4);
    *p++ = total; *p++ = 1; *p++ = 36;
    memcpy(p, major >= 5 ? "SHEX" : "SHDR", 4); p++;
    *p++ = (u32)(8 + n * 4);
    *p++ = ((u32)type << 16) | ((u32)major << 4);
    *p++ = (u32)(n + 2);
    memcpy(p, code, (size_t)n * 4);
    return total;
}

static void test_integers(void)
{
    /* ps_4_0: integer and mask instructions on v1 (floats converted to ints), a loop with breakc, if_z / else, an indexable temporary written at run time */
    u32 c[256]; int n = 0;
    #define E(...) do { const u32 w_[] = { __VA_ARGS__ }; memcpy(c + n, w_, sizeof w_); n += (int)(sizeof w_ / 4); } while (0)
    E(OPC(98, 3) | (2u << 11), DST(V, 1, 15));
    E(OPC(101, 3), DST(O_, 0, 15));
    E(OPC(101, 3), DST(O_, 1, 15));
    E(OPC(104, 2), 6);
    E(OPC(105, 4), 0, 4, 4);
    E(OPC(27, 5), DST(R, 0, 15), SRC(V, 1, 0xE4));                               /* ftoi r0, v1 */
    E(OPC(30, 10), DST(R, 1, 15), SRC(R, 0, 0xE4), IMM4(5, -3, 100, 1));         /* iadd r1, r0, (5, -3, 100, 1) */
    E(OPC(41, 7), DST(R, 1, 1), SRC1(R, 1, 0), IMM1(2));                         /* ishl r1.x, r1.x, 2 */
    E(OPC(1, 10), DST(R, 2, 15), SRC(R, 1, 0xE4), IMM4(0xFF, 0xF, 0xFFFF, 3));   /* and r2, r1, (0xFF, 0xF, 0xFFFF, 3) */
    E(OPC(34, 7), DST(R, 3, 1), SRC1(R, 0, 0), SRC1(R, 0, 1));                   /* ilt r3.x, r0.x, r0.y */
    E(OPC(55, 9), DST(R, 3, 2), SRC1(R, 3, 0), SRC1(R, 2, 0), SRC1(R, 2, 1));    /* movc r3.y, r3.x, r2.x, r2.y */
    /* r4.x = 0; loop { breakc_nz (r4.x >= 4); x0[r4.x] = itof(r4.x) * 2; r4.x++ } */
    E(OPC(54, 5), DST(R, 4, 1), IMM1(0));
    E(OPC(48, 1));                                                               /* loop */
    E(OPC(33, 7), DST(R, 4, 2), SRC1(R, 4, 0), IMM1(4));                         /* ige r4.y, r4.x, 4 */
    E(OPC(3, 3) | (1u << 18), SRC1(R, 4, 1));                                    /* breakc_nz r4.y */
    E(OPC(43, 5), DST(R, 5, 15), SRC(R, 4, 0x00));                               /* itof r5, r4.xxxx */
    E(OPC(0, 9), 2u | (15u << 4) | (3u << 12) | (2u << 20) | (2u << 25), 0, SRC1(R, 4, 0), SRC(R, 5, 0xE4), SRC(R, 5, 0xE4));   /* add x0[r4.x], r5, r5 */
    E(OPC(30, 7), DST(R, 4, 1), SRC1(R, 4, 0), IMM1(1));                         /* iadd r4.x, r4.x, 1 */
    E(OPC(22, 1));                                                               /* endloop */
    /* o0 = (itof(r3.y), itof(r2.y), x0[r0.w & 3].x, itof(r1.z)); */
    E(OPC(1, 7), DST(R, 5, 1), SRC1(R, 0, 3), IMM1(3));                          /* and r5.x, r0.w, 3 */
    E(OPC(43, 5), DST(O_, 0, 1), SRC1(R, 3, 1));
    E(OPC(43, 5), DST(O_, 0, 2), SRC1(R, 2, 1));
    E(OPC(54, 7), DST(O_, 0, 4), 2u | (2u << 2) | (0u << 4) | (3u << 12) | (2u << 20) | (2u << 25), 0, SRC1(R, 5, 0));          /* mov o0.z, x0[r5.x].x */
    E(OPC(43, 5), DST(O_, 0, 8), SRC1(R, 1, 2));
    /* if_z r3.x: o1 = 1 else o1 = v1 endif */
    E(OPC(31, 3), SRC1(R, 3, 0));                                                /* if_z r3.x */
    E(OPC(54, 8), DST(O_, 1, 15), IMM4(0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000));
    E(OPC(18, 1));                                                               /* else */
    E(OPC(54, 5), DST(O_, 1, 15), SRC(V, 1, 0xE4));
    E(OPC(21, 1));                                                               /* endif */
    E(OPC(62, 1));                                                               /* ret */
    #undef E
    u32 blob[320];
    size_t size = make_blob(blob, DXBC_PIXEL, 4, c, n);
    run r; float w[L][4], w1[L][4];
    cur = "hand-assembled ps_4_0 (ftoi, iadd, ishl, and, ilt, movc, loop / breakc_nz, itof, x0[r.x], if_z / else)";
    run_shader(&r, blob, size, 0);
    FOR_L {
        int v[4];
        for (int k = 0; k < 4; k++) v[k] = (int)vin(1, k, l);
        int r1[4] = { (v[0] + 5) << 2, v[1] - 3, v[2] + 100, v[3] + 1 }, r2[4] = { r1[0] & 0xFF, r1[1] & 0xF, r1[2] & 0xFFFF, r1[3] & 3 };
        int lt = v[0] < v[1];
        w[l][0] = (float)(lt ? r2[0] : r2[1]); w[l][1] = (float)r2[1]; w[l][2] = (float)((v[3] & 3) * 2); w[l][3] = (float)r1[2];
        for (int k = 0; k < 4; k++) w1[l][k] = lt ? vin(1, k, l) : 1.0f;
    }
    expect(&r, r.ok ? r.sh.color_reg[0] : -1, "o0", w, 15);
    expect(&r, r.ok ? r.sh.color_reg[1] : -1, "o1", w1, 15);
    done(&r);
}

static void test_system_values(void)
{
    /* vs_5_0: SV_InstanceID and SV_VertexID -> a position; ps_4_0: SV_Position (w = 1 / gl_FragCoord.w), SV_IsFrontFace, resinfo, ld, sample_c_lz, SV_Depth */
    u32 c[256], blob[320]; int n = 0;
    #define E(...) do { const u32 w_[] = { __VA_ARGS__ }; memcpy(c + n, w_, sizeof w_); n += (int)(sizeof w_ / 4); } while (0)
    E(OPC(96, 4), DST(V, 0, 1), 8);                                              /* dcl_input_sgv v0.x, instance_id */
    E(OPC(96, 4), DST(V, 1, 1), 6);                                              /* dcl_input_sgv v1.x, vertex_id */
    E(OPC(103, 4), DST(O_, 0, 15), 1);                                           /* dcl_output_siv o0, position */
    E(OPC(104, 2), 1);
    E(OPC(43, 5), DST(R, 0, 1), SRC1(V, 0, 0));                                  /* itof r0.x, v0.x */
    E(OPC(43, 5), DST(R, 0, 2), SRC1(V, 1, 0));                                  /* itof r0.y, v1.x */
    E(OPC(54, 8), DST(R, 0, 12), IMM4(0, 0, 0x3F000000, 0x3F800000));            /* mov r0.zw, (0.5, 1) */
    E(OPC(54, 5), DST(O_, 0, 15), SRC(R, 0, 0xE4));
    E(OPC(62, 1));
    size_t size = make_blob(blob, DXBC_VERTEX, 5, c, n);
    run r; float w[L][4];
    cur = "hand-assembled vs_5_0 (SV_InstanceID, SV_VertexID)";
    run_shader(&r, blob, size, 7);
    FOR_L { w[l][0] = (float)(l / 4); w[l][1] = (float)(7 + l); w[l][2] = 0.5f; w[l][3] = 1; }
    expect(&r, r.ok ? r.sh.pos_reg : -1, "SV_Position", w, 15);
    done(&r);

    n = 0;
    E(OPC(100, 4) | (2u << 11), DST(V, 0, 15), 1);                               /* dcl_input_ps_siv linear v0, position */
    E(OPC(99, 4) | (1u << 11), DST(V, 1, 1), 9);                                 /* dcl_input_ps_sgv constant v1.x, is_front_face */
    E(OPC(98, 3) | (2u << 11), DST(V, 2, 15));                                   /* dcl_input_ps linear v2 */
    E(OPC(88, 4) | (3u << 11), 0x00107000u | 0, 0, 0x5555);                      /* dcl_resource_texture2d t0 */
    E(OPC(90, 3) | (1u << 11), 0x00106000u, 1);                                  /* dcl_sampler s1, comparison */
    E(OPC(101, 3), DST(O_, 0, 15));
    E(OPC(101, 3), DST(O_, 1, 15));
    E(OPC(104, 2), 3);
    E(OPC(54, 5), DST(O_, 0, 15), SRC(V, 0, 0xE4));                              /* mov o0, v0 */
    E(OPC(61, 7) | (2u << 11), DST(R, 0, 15), IMM1(1), SRC(7, 0, 0xE4));         /* resinfo_uint r0, 1, t0 */
    E(OPC(43, 5), DST(R, 0, 15), SRC(R, 0, 0xE4));                               /* itof r0, r0 */
    E(OPC(27, 5), DST(R, 1, 15), SRC(V, 2, 0xE4));                               /* ftoi r1, v2 */
    E(OPC(45, 7), DST(R, 1, 15), SRC(R, 1, 0xE4), SRC(7, 0, 0xE4));              /* ld r1, r1, t0 */
    E(OPC(71, 11), DST(R, 2, 1), SRC(V, 2, 0xE4), SRC(7, 0, 0xE4), 0x00106000u, 1, SRC1(V, 2, 2));   /* sample_c_lz r2.x, v2, t0, s1, v2.z */
    E(OPC(1, 7), DST(R, 2, 2), SRC1(V, 1, 0), IMM1(0x40000000));                 /* and r2.y, v1.x, 2.0 */
    E(OPC(0, 7), DST(R, 2, 2), SRC1(R, 2, 1), SRC1(R, 2, 0));                    /* add r2.y, r2.y, r2.x */
    E(OPC(54, 5), DST(O_, 1, 1), SRC1(R, 0, 0));                                 /* o1.x = width of mip 1 */
    E(OPC(54, 5), DST(O_, 1, 2), SRC1(R, 0, 3));                                 /* o1.y = levels */
    E(OPC(54, 5), DST(O_, 1, 4), SRC1(R, 1, 0));                                 /* o1.z = ld().x */
    E(OPC(54, 5), DST(O_, 1, 8), SRC1(R, 2, 1));                                 /* o1.w = front * 2 + sample_c */
    E(OPC(54, 4), 0x0000C001u, SRC1(V, 2, 3));                                   /* mov oDepth, v2.w */
    E(OPC(62, 1));
    #undef E
    size = make_blob(blob, DXBC_PIXEL, 4, c, n);
    float w1[L][4];
    cur = "hand-assembled ps_4_0 (SV_Position, SV_IsFrontFace, resinfo, ld, sample_c_lz, oDepth)";
    run_shader(&r, blob, size, 0);
    CHECK(r.ok && r.sh.npairs == 2 && r.sh.pair[1].compare && r.sh.ir.writes_depth, "pairs: resinfo / ld without a sampler, the comparison sampler; depth output");
    FOR_L {
        for (int k = 0; k < 3; k++) w[l][k] = fragcoord(k, l);
        w[l][3] = 1.0f / fragcoord(3, l);
        w1[l][0] = 32; w1[l][1] = 7; w1[l][2] = (float)(int)vin(2, 0, l);
        w1[l][3] = (float)((l >> 2) & 1) * 2.0f + vin(2, 2, l);              /* the stub returns the reference for a shadow lookup */
    }
    expect(&r, r.ok ? r.sh.color_reg[0] : -1, "SV_Position", w, 15);
    expect(&r, r.ok ? r.sh.color_reg[1] : -1, "resinfo / ld / sample_c_lz / is_front_face", w1, 15);
    FOR_L w[l][0] = vin(2, 3, l);
    expect(&r, r.ok ? r.sh.depth_reg : -1, "oDepth", w, 1);
    done(&r);
}

static void test_errors(void)
{
    dxbc_shader sh; char err[160];
    u32 blob[64];
    static const u32 ret[] = { OPC(62, 1) };
    cur = "errors";
    static const char *const kinds[] = { NULL, NULL, "geometry", "hull", "domain", "compute" };
    for (int type = DXBC_GEOMETRY; type <= DXBC_COMPUTE; type++) {
        size_t size = make_blob(blob, type, 5, ret, 1);
        CHECK(!dxbc_translate(blob, size, 0, &sh, err, sizeof err) && strstr(err, kinds[type]) && strstr(err, "not supported") && dxbc_type(blob, size) == type, "%s shaders are refused (%s)", kinds[type], err);
    }
    static const u32 udiv[] = { OPC(104, 2), 2, OPC(78, 9), DST(R, 0, 1), DST(R, 1, 1), SRC1(R, 0, 0), SRC1(R, 1, 0), OPC(62, 1) };
    size_t size = make_blob(blob, DXBC_PIXEL, 4, udiv, (int)(sizeof udiv / 4));
    CHECK(!dxbc_translate(blob, size, 0, &sh, err, sizeof err) && strstr(err, "not supported"), "udiv is reported as unsupported (%s)", err);
    CHECK(!dxbc_translate("DXBCnot a real container at all, just text....", 44, 0, &sh, err, sizeof err) && dxbc_type("abcd", 4) == -1, "a broken container is refused");
    CHECK(!dxbc_translate(t11_ps4, 40, 0, &sh, err, sizeof err), "a truncated container is refused");
}

int main(void)
{
    test_vs(t11_vs4, sizeof t11_vs4, "vs_4_0 from HLSL (constant buffers, SV_VertexID, indexable temporaries)");
    test_vs(t11_vs5, sizeof t11_vs5, "vs_5_0 from HLSL");
    test_ps(t11_ps4, sizeof t11_ps4, "ps_4_0 from HLSL (sample, sample_l, loop with an integer bound, movc, discard, SV_Position)");
    test_ps(t11_ps5, sizeof t11_ps5, "ps_5_0 from HLSL");
    test_integers();
    test_system_values();
    test_errors();
    printf("%s d3d11 shader translator (DXBC SM4 / SM5 -> IR, interpreter and JIT): %d of %d checks passed\n", fails ? "FAIL" : "PASS", total - fails, total);
    return fails ? 1 : 0;
}
