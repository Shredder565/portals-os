/*
 * glsltest.c - unit tests of the GLSL compiler (host): shaders that must
 * compile, errors that must be reported with the right line number, and
 * fragment shaders run through the IR interpreter whose result is known.
 */
#include "sw.h"
#include <stdio.h>
#include <math.h>

static int fails, total;
#define CHECK(ok, ...) do { total++; if (!(ok)) { fails++; printf("FAIL glsl: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void expect_error(int stage, const char *src, int line, const char *what)
{
    char *log = NULL, want[32];
    glsl_shader *s = glsl_compile(stage, src, &log);
    snprintf(want, sizeof want, "ERROR: 0:%d:", line);
    CHECK(!s && log && strstr(log, want) && (!what || strstr(log, what)), "expected \"%s ...%s\" for:\n%s\n   got: %s", want, what ? what : "", src, s ? "(compiled)" : log);
    glsl_shader_free(s); free(log);
}
static void expect_ok(int stage, const char *src)
{
    char *log = NULL;
    glsl_shader *s = glsl_compile(stage, src, &log);
    CHECK(s != NULL, "should compile:\n%s\n   got: %s", src, log ? log : "");
    glsl_shader_free(s); free(log);
}

static void tex_stub(void *ctx, int unit, int op, int target, const float *const co[4], const float *const a1[4], const float *const a2[4], float out[4][SW_LANES], int fragment)
{
    (void)ctx; (void)op; (void)target; (void)a1; (void)a2; (void)fragment;
    for (int l = 0; l < SW_LANES; l++) { out[0][l] = co[0][l]; out[1][l] = co[1][l]; out[2][l] = (float)unit; out[3][l] = 1; }
}

/* run "void main()" of a fragment shader with varying vec4 v = (lane, lane / 15, 1, 2) and uniform float u = 3; check gl_FragColor per lane */
static void expect_value(const char *name, const char *body, void (*ref)(float lane, float *rgba), float eps)
{
    char fs[4096], *log = NULL, *l2 = NULL, *l3 = NULL;
    snprintf(fs, sizeof fs, "#version 120\nvarying vec4 v; uniform float u; uniform sampler2D tex; uniform vec3 arr[4]; uniform mat3 m3;\n%s\n", body);
    glsl_shader *f = glsl_compile(GLSL_FRAGMENT, fs, &log);
    glsl_shader *v = glsl_compile(GLSL_VERTEX, "#version 120\nvarying vec4 v;\nvoid main() { v = gl_Vertex; gl_Position = gl_Vertex; }\n", &l2);
    glsl_program *p = f && v ? glsl_link(v, f, NULL, NULL, &l3) : NULL;
    CHECK(p != NULL, "%s: does not build: %s%s%s", name, log ? log : "", l2 ? l2 : "", l3 ? l3 : "");
    if (p) {
        float (*U)[4] = calloc((size_t)p->nslots + 1, 16);
        int e, i;
        if ((i = glsl_find_uniform(p, "u", &e)) >= 0) U[p->uniforms[i].slot][0] = 3;
        if ((i = glsl_find_uniform(p, "tex", &e)) >= 0) U[p->uniforms[i].slot][0] = 5;
        if ((i = glsl_find_uniform(p, "arr", &e)) >= 0) for (int k = 0; k < 4; k++) { U[p->uniforms[i].slot + k][0] = (float)k; U[p->uniforms[i].slot + k][1] = (float)(k * 10); U[p->uniforms[i].slot + k][2] = 0.5f; }
        if ((i = glsl_find_uniform(p, "m3", &e)) >= 0) { float m[9] = { 2, 0, 0, 0, 3, 0, 1, 1, 1 }; for (int c = 0; c < 3; c++) for (int r = 0; r < 3; r++) U[p->uniforms[i].slot + c][r] = m[c * 3 + r]; }
        sw_reg *R = pgl_aligned_alloc(sizeof(sw_reg) * (size_t)(p->fs.nregs + 1));
        sw_ir_load(&p->fs, R, (const float (*)[4])U);
        for (i = 0; i < p->nfs_in; i++) for (int l = 0; l < SW_LANES; l++) {
            sw_reg *r = &R[p->fs_in[i].reg];
            r->r[0][l] = (float)l; r->r[1][l] = (float)l / 15.0f; r->r[2][l] = 1; r->r[3][l] = 2;
        }
        sw_ir_env env;
        memset(&env, 0, sizeof env);
        env.uniforms = (const float (*)[4])U; env.fragment = 1; env.ddy_sign = 1; env.tex = tex_stub;
        /* the JIT must agree with the interpreter bit for bit (SSE2 and, where the CPU has it, AVX2) */
        sw_reg *R0 = pgl_aligned_alloc(sizeof(sw_reg) * (size_t)(p->fs.nregs + 1));
        memcpy(R0, R, sizeof(sw_reg) * (size_t)p->fs.nregs);
        sw_ir_exec(&p->fs, R, &env);
        for (int mode = SW_JIT_SSE2; mode <= sw_jit_cpu(); mode++) {
            sw_jit *j = sw_jit_compile(&p->fs, mode == SW_JIT_AVX2);
            sw_reg *Rj = pgl_aligned_alloc(sizeof(sw_reg) * (size_t)(p->fs.nregs + 1));
            memcpy(Rj, R0, sizeof(sw_reg) * (size_t)p->fs.nregs);
            sw_ir_env ej = env;
            if (j) sw_jit_run(j, Rj, &ej);
            int jr = 0, jc = 0, jl = 0;
            CHECK(j && sw_regs_equal(R, Rj, p->fs.nregs, &jr, &jc, &jl) && !memcmp(ej.kill, env.kill, sizeof ej.kill),
                  "%s: the %s JIT %s (r%d.%c lane %d)", name, mode == SW_JIT_AVX2 ? "AVX2" : "SSE2", j ? "differs from the interpreter" : "did not compile", jr, "xyzw"[jc], jl);
            sw_jit_free(j); pgl_aligned_free(Rj);
        }
        pgl_aligned_free(R0);
        int bad = 0;
        float got[4] = { 0 }, want[4] = { 0 };
        int badlane = -1;
        for (int l = 0; l < SW_LANES && !bad; l++) {
            float w[4] = { 0, 0, 0, 0 };
            ref((float)l, w);
            if (w[0] == -1000.0f) { if (!env.kill[l]) { bad = 1; badlane = l; } continue; }       /* expects discard */
            if (env.kill[l]) { bad = 1; badlane = l; continue; }
            for (int c = 0; c < 4; c++) {
                float g = p->color_reg[0] >= 0 ? R[p->color_reg[0]].r[c][l] : 0;
                if (!(fabsf(g - w[c]) <= eps * (1 + fabsf(w[c])))) { bad = 1; badlane = l; memcpy(want, w, sizeof w); for (int k = 0; k < 4; k++) got[k] = R[p->color_reg[0]].r[k][l]; }
            }
        }
        CHECK(!bad, "%s: lane %d: got (%g %g %g %g), expected (%g %g %g %g)", name, badlane, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
        pgl_aligned_free(R); free(U);
    }
    glsl_program_free(p); glsl_shader_free(f); glsl_shader_free(v); free(log); free(l2); free(l3);
}

static void r_arith(float l, float *o) { o[0] = l * 3 + 1; o[1] = (l / 15.0f) * (l / 15.0f); o[2] = 1.0f / 2.0f; o[3] = fmodf(l, 4.0f); }
static void r_loop(float l, float *o) { float s = 0; for (int i = 0; i < 10; i++) { if (i == 3) continue; if ((float)i > l) break; s += (float)i; } o[0] = s; o[1] = l < 5 ? 1 : 2; o[2] = 0; o[3] = 1; }
static void r_func(float l, float *o) { float x = l / 15.0f; o[0] = x > 0.5f ? 1.0f : x * 2; o[1] = sqrtf(l * l + 1); o[2] = 7; o[3] = 24; }
static void r_discard(float l, float *o) { if (((int)l & 3) == 1) { o[0] = -1000.0f; return; } o[0] = o[1] = o[2] = o[3] = l; }
static void r_vec(float l, float *o) { o[0] = 2; o[1] = l; o[2] = l / 15.0f; o[3] = l * l + (l / 15.0f) * (l / 15.0f) + 1; }
static void r_mat(float l, float *o) { float x = l, y = l / 15.0f, z = 1; o[0] = 2 * x + z; o[1] = 3 * y + z; o[2] = z; o[3] = 2 * 3 * 1; }
static void r_builtin(float l, float *o) { float x = l / 15.0f; o[0] = sinf(l) * 0.5f + cosf(l) * 0.25f; o[1] = powf(x + 0.5f, 2.5f); o[2] = x < 0.25f ? 0 : x > 0.75f ? 1 : ((x - 0.25f) / 0.5f) * ((x - 0.25f) / 0.5f) * (3 - 2 * ((x - 0.25f) / 0.5f)); o[3] = expf(-x) + logf(l + 1) + floorf(l * 0.3f) + atan2f(l, 3); }
static void r_array(float l, float *o) { int i = (int)l & 3; o[0] = (float)i; o[1] = (float)(i * 10); o[2] = 0.5f + (float)((i + 1) & 3); o[3] = 6; }
static void r_tex(float l, float *o) { o[0] = l * 0.5f; o[1] = l / 15.0f; o[2] = 5; o[3] = 1; }
static void r_struct(float l, float *o) { o[0] = l + 2; o[1] = 4; o[2] = l * 2; o[3] = 9; }
static void r_while(float l, float *o) { int n = 0; float x = l; while (x > 1) { x *= 0.5f; n++; } int k = 0; do { k += 2; } while ((float)k < l); o[0] = (float)n; o[1] = x; o[2] = (float)k; o[3] = (int)l % 3; }
static void r_ret(float l, float *o) { o[0] = l < 4 ? 10 : l < 8 ? 20 : 30; o[1] = l < 8 ? 1 : 0; o[2] = 5; o[3] = 1; }
static void r_pp(float l, float *o) { o[0] = 42; o[1] = 3 * l; o[2] = 120; o[3] = 7; }
static void r_switch(float l, float *o) { int i = (int)l % 5; o[0] = i == 0 ? 1 : i == 1 || i == 2 ? 23 : i == 3 ? 3 : 99; o[1] = 0; o[2] = 0; o[3] = 1; }

int main(void)
{
    /* ---- must compile ---- */
    expect_ok(GLSL_VERTEX, "void main() { gl_Position = ftransform(); gl_FrontColor = gl_Color; gl_TexCoord[0] = gl_MultiTexCoord0; }");
    expect_ok(GLSL_FRAGMENT, "#version 330 core\nin vec2 uv; out vec4 c; uniform sampler2D t; uniform samplerCube e;\nvoid main() { c = texture(t, uv) + textureLod(t, uv, 1.0) + texture(e, vec3(uv, 1.0)) + vec4(textureSize(t, 0), 0, 0) + texelFetch(t, ivec2(1, 2), 0); }");
    expect_ok(GLSL_FRAGMENT, "#version 130\nprecision highp float;\nin vec3 n; out vec4 o;\nstruct L { vec3 p; float k[2]; };\nuniform L ls[3];\nvoid main() { vec3 s = vec3(0); for (int i = 0; i < 3; ++i) s += ls[i].p * ls[i].k[1]; o = vec4(normalize(n) * s, 1); }");
    expect_ok(GLSL_VERTEX, "#version 330\nlayout(location = 0) in vec4 p; layout(location = 2) in mat4 inst; uniform mat4 vp; flat out int id; out vec3 w;\nvoid main() { mat3 nm = transpose(inverse(mat3(inst))); w = nm * p.xyz; id = gl_VertexID + gl_InstanceID; gl_Position = vp * inst * p; gl_PointSize = 2.0; }");
    expect_ok(GLSL_FRAGMENT, "#ifdef GL_ES\nprecision mediump float;\n#endif\n#define SQ(x) ((x) * (x))\n#define N 4\n#if N > 3 && defined(SQ)\nvarying vec2 a;\n#else\n#error no\n#endif\nvoid main() { float f[N]; f[0] = SQ(a.x); gl_FragColor = vec4(f[0], dFdx(a.x), fwidth(a.y), 1.0); }");
    expect_ok(GLSL_FRAGMENT, "uniform bool flag; uniform int mode; varying vec3 c;\nvoid main() { vec3 r = flag ? c.bgr : c; if (mode == 1) r = vec3(dot(r, vec3(0.3, 0.6, 0.1))); else if (mode == 2) r = 1.0 - r; bvec3 g = greaterThan(r, vec3(0.5)); if (any(g) && !all(g)) r *= 0.5; gl_FragData[0] = vec4(r, 1.0); }");
    /* ---- errors with line numbers ---- */
    expect_error(GLSL_FRAGMENT, "void main()\n{\n  vec3 a = vec3(1.0);\n  a = b;\n}\n", 4, "undeclared");
    expect_error(GLSL_FRAGMENT, "void main() {\n  float x = 1.0\n  gl_FragColor = vec4(x);\n}\n", 3, "expected ';'");
    expect_error(GLSL_FRAGMENT, "uniform vec3 c;\nvoid main() {\n  vec2 v = c;\n}\n", 3, "cannot convert");
    expect_error(GLSL_FRAGMENT, "void main() {\n  vec3 a; vec2 b;\n\n  gl_FragColor = vec4(a * b, 1.0);\n}\n", 4, "operator *");
    expect_error(GLSL_VERTEX, "attribute vec3 p;\nvoid main() {\n  p = vec3(0.0);\n  gl_Position = vec4(p, 1.0);\n}\n", 3, "cannot be assigned");
    expect_error(GLSL_FRAGMENT, "float f(float x) { return x; }\nvoid main() {\n  gl_FragColor = vec4(f(1.0, 2.0));\n}\n", 3, "no matching overload");
    expect_error(GLSL_FRAGMENT, "void main() {\n  gl_FragColor = vec4(nosuch(1.0));\n}\n", 2, "no such function");
    expect_error(GLSL_FRAGMENT, "#version 120\n\n#if 1\nvoid main() { }\n", 5, "#endif");
    expect_error(GLSL_FRAGMENT, "void main() {\n  vec3 v;\n  v.xyzw = vec4(1.0);\n}\n", 3, "swizzle");
    expect_error(GLSL_FRAGMENT, "void main() {\n  int i = 1.5;\n}\n", 2, "cannot convert");
    expect_error(GLSL_FRAGMENT, "/* comment\n spanning */ void main() {\n  if (1.0) discard;\n}\n", 3, "bool");
    expect_error(GLSL_FRAGMENT, "#version 999\nvoid main() { }\n", 1, "version");
    expect_error(GLSL_FRAGMENT, "#define A(x) x +\nvoid main() {\n  float f = A(1.0, 2.0) 1.0;\n}\n", 3, "macro");
    expect_error(GLSL_FRAGMENT, "void main() {\n  float a[3];\n  a[5] = 1.0;\n}\n", 3, "out of range");
    expect_error(GLSL_FRAGMENT, "void main() { break; }\n", 1, "break");
    expect_error(GLSL_FRAGMENT, "struct S { float a; };\nvoid main() {\n  S s;\n  s.b = 1.0;\n}\n", 4, "no member");
    expect_error(GLSL_FRAGMENT, "float f(float x);\nvoid g() { }\n", 3, "main");
    expect_error(GLSL_FRAGMENT, "void main() {\n  vec4 c = texture2D(1.0, vec2(0.0));\n}\n", 2, "texture2D");
    expect_error(GLSL_FRAGMENT, "void main() {\n  float x = 1.0 $ 2.0;\n}\n", 2, "unexpected character");
    /* ---- link errors ---- */
    {
        char *l1 = NULL, *l2 = NULL, *l3 = NULL;
        glsl_shader *v = glsl_compile(GLSL_VERTEX, "void main() { gl_Position = gl_Vertex; }", &l1);
        glsl_shader *f = glsl_compile(GLSL_FRAGMENT, "varying vec2 uv;\nvoid main() { gl_FragColor = vec4(uv, 0.0, 1.0); }", &l2);
        glsl_program *p = v && f ? glsl_link(v, f, NULL, NULL, &l3) : NULL;
        CHECK(!p && l3 && strstr(l3, "uv"), "link must fail on a varying the vertex shader lacks: %s", l3 ? l3 : "");
        glsl_program_free(p); glsl_shader_free(v); glsl_shader_free(f); free(l1); free(l2); free(l3);
        l1 = l2 = l3 = NULL;
        v = glsl_compile(GLSL_VERTEX, "float f(float x) { return f(x) + 1.0; }\nvoid main() { gl_Position = vec4(f(1.0)); }", &l1);
        f = glsl_compile(GLSL_FRAGMENT, "void main() { gl_FragColor = vec4(1.0); }", &l2);
        p = v && f ? glsl_link(v, f, NULL, NULL, &l3) : NULL;
        CHECK(!p && l3 && strstr(l3, "recursion"), "recursion must be refused: %s", l3 ? l3 : "");
        glsl_program_free(p); glsl_shader_free(v); glsl_shader_free(f); free(l1); free(l2); free(l3);
    }
    /* ---- results ---- */
    expect_value("arithmetic", "void main() { gl_FragColor = vec4(v.x * u + 1.0, v.y * v.y, v.z / v.w, mod(v.x, 4.0)); }", r_arith, 1e-5f);
    expect_value("loop/continue/break", "void main() { float s = 0.0; for (int i = 0; i < 10; i++) { if (i == 3) continue; if (float(i) > v.x) break; s += float(i); }\n gl_FragColor = vec4(s, v.x < 5.0 ? 1.0 : 2.0, 0.0, 1.0); }", r_loop, 1e-5f);
    expect_value("functions", "float f(float x) { if (x > 0.5) return 1.0; return x * 2.0; }\nvoid g(in float a, out float b, inout float c) { b = a + 4.0; c *= 2.0; }\nint fact(int n) { int r = 1; for (int i = 2; i <= n; i++) r *= i; return r; }\n"
                 "void main() { float b; float c = 12.0; g(u, b, c); gl_FragColor = vec4(f(v.y), length(vec2(v.x, 1.0)), b, c); gl_FragColor.a = float(fact(4)); }", r_func, 1e-5f);
    expect_value("discard", "void main() { if (mod(v.x, 4.0) == 1.0) discard; gl_FragColor = vec4(v.x); }", r_discard, 1e-5f);
    expect_value("vectors", "void main() { vec3 a = v.xyz; vec4 r = vec4(a.zz + a.z, 0.0, 0.0).xyxy; r.yz = a.xy; r.w = dot(a, a); r.x = v.wzyx.x; gl_FragColor = r; }", r_vec, 1e-5f);
    expect_value("matrices", "void main() { vec3 r = m3 * v.xyz; mat3 t = transpose(m3); gl_FragColor = vec4(r, determinant(t)); }", r_mat, 1e-4f);
    expect_value("built-ins", "void main() { float x = v.y; gl_FragColor = vec4(sin(v.x) * 0.5 + cos(v.x) * 0.25, pow(x + 0.5, 2.5), smoothstep(0.25, 0.75, x), exp(-x) + log(v.x + 1.0) + floor(v.x * 0.3) + atan(v.x, 3.0)); }", r_builtin, 2e-4f);
    expect_value("uniform arrays", "void main() { int i = int(mod(v.x, 4.0)); vec3 a = arr[i]; float t[4]; for (int k = 0; k < 4; k++) t[k] = float(k); gl_FragColor = vec4(a.xy, a.z + t[int(mod(float(i) + 1.0, 4.0))], t[1] + t[2] + t[3]); }", r_array, 1e-5f);
    expect_value("texture", "void main() { gl_FragColor = texture2D(tex, vec2(v.x * 0.5, v.y)); }", r_tex, 1e-5f);
    expect_value("structs", "struct P { vec2 a; float b[2]; };\nP mk(float x) { P p; p.a = vec2(x, 4.0); p.b[0] = x * 2.0; p.b[1] = 9.0; return p; }\nvoid main() { P p = mk(v.x); P q = p; q.a.x += 2.0; gl_FragColor = vec4(q.a, q.b[0], p.b[1]); }", r_struct, 1e-5f);
    expect_value("while/do", "void main() { int n = 0; float x = v.x; while (x > 1.0) { x *= 0.5; n++; } int k = 0; do { k += 2; } while (float(k) < v.x);\n gl_FragColor = vec4(float(n), x, float(k), float(int(v.x) - 3 * (int(v.x) / 3))); }", r_while, 1e-5f);
    expect_value("early return", "float pick(float x) { if (x < 4.0) return 10.0; for (int i = 0; i < 3; i++) { if (x < 8.0) return 20.0; } return 30.0; }\nvoid main() { gl_FragColor = vec4(pick(v.x), 0.0, 5.0, 1.0); if (v.x < 8.0) { gl_FragColor.g = 1.0; return; } gl_FragColor.g = 0.0; }", r_ret, 1e-5f);
    expect_value("preprocessor", "#define ANSWER 42\n#define MUL(a, b) ((a) * (b))\n#define CAT(a, b) a##b\n#if defined(ANSWER) && ANSWER == 42 && !defined(NOPE)\n#define OK 1\n#elif 1\n#define OK 0\n#endif\n#undef NOPE\n"
                 "void main() { float CAT(va, lue) = 7.0; gl_FragColor = vec4(float(ANSWER * OK), MUL(3.0, v.x), float(__VERSION__), value); }", r_pp, 1e-5f);
    expect_value("switch", "void main() { int i = int(v.x) - 5 * (int(v.x) / 5); float r = 0.0; switch (i) { case 0: r = 1.0; break; case 1: r += 20.0; case 2: r += 3.0; if (i == 1) break; r = 23.0; break; case 3: r = 3.0; break; default: r = 99.0; }\n gl_FragColor = vec4(r, 0.0, 0.0, 1.0); }", r_switch, 1e-5f);
    printf("%s glsl compiler unit tests: %d of %d checks passed\n", fails ? "FAIL" : "PASS", total - fails, total);
    return fails ? 1 : 0;
}
