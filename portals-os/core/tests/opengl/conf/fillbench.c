/*
 * fillbench.c - host micro-benchmarks of the software backend's fill rate:
 * Portals GL built for the build host (conf/host.c), a 640x480 target,
 * full-screen quads. Prints for each case the megapixels shaded and written
 * per second:
 *
 *   FILLBENCH case=NAME jit=interpreter|sse2|avx2 hiz=0|1 threads=N mpix_s=...
 *
 *   flat      fixed function, one colour (the smallest fragment program)
 *   textured  fixed function, bilinear texture * colour
 *   arith     GLSL: mixes, dot products, clamps, a branch (all compiled in line by the JIT)
 *   transc    GLSL: sin, pow, exp2, normalize (transcendental functions: the JIT calls the interpreter's code)
 *   overdraw  eight opaque layers of `arith`, nearest first, depth test LESS: what is left to shade when
 *             the hierarchical depth test rejects the hidden layers (hiz=1) and when it does not (hiz=0).
 *             Its mpix_s counts the pixels of all eight layers per second (the work asked for).
 * run.sh runs it with PGL_JIT=0|sse2|avx2 and PGL_HIZ=0|1.
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int harness_init(int w, int h, int core);
void harness_done(void);
const char *harness_jit_name(void);
void harness_counters(unsigned long long *frags, unsigned long long *hiz_blocks, unsigned long long *hiz_tiles);
#define W 640
#define H 480

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static GLuint build(const char *vs, const char *fs)
{
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    GLint ok = 0;
    glShaderSource(v, 1, &vs, NULL); glCompileShader(v); glShaderSource(f, 1, &fs, NULL); glCompileShader(f);
    glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p); glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[512]; glGetProgramInfoLog(p, sizeof log, NULL, log); fprintf(stderr, "fillbench: %s\n", log); exit(1); }
    return p;
}
static const char *vs_src = "#version 120\nvarying vec2 uv; void main() { uv = gl_MultiTexCoord0.xy; gl_Position = gl_Vertex; }\n";
static const char *arith_fs =
    "#version 120\nvarying vec2 uv; uniform vec4 tint;\n"
    "void main() { vec3 a = vec3(uv, 0.5), b = vec3(1.0 - uv.y, uv.x, 0.25); float d = clamp(dot(a, b), 0.0, 1.0);\n"
    "  vec3 c = mix(a, b, d) * tint.rgb + vec3(0.1); if (uv.x > 0.5) c = c.zyx * 0.9; gl_FragColor = vec4(min(c, vec3(1.0)), 1.0); }\n";
static const char *transc_fs =
    "#version 120\nvarying vec2 uv; uniform vec4 tint;\n"
    "void main() { vec3 n = normalize(vec3(uv - 0.5, 0.3)); float s = pow(max(n.z, 0.0), 24.0);\n"
    "  float w = sin(uv.x * 40.0) * 0.5 + 0.5; gl_FragColor = vec4(tint.rgb * (0.2 + 0.8 * n.z) + s + exp2(-8.0 * w) * 0.1, 1.0); }\n";

static void quad(float z)
{
    glBegin(GL_TRIANGLE_STRIP);
    glTexCoord2f(0, 0); glVertex3f(-1, -1, z); glTexCoord2f(1, 0); glVertex3f(1, -1, z); glTexCoord2f(0, 1); glVertex3f(-1, 1, z); glTexCoord2f(1, 1); glVertex3f(1, 1, z);
    glEnd();
}
/* draw `layers` quads per frame for about `seconds`; returns megapixels per second (requested: layers * W * H per frame) */
static void run(const char *name, int layers, int depth, double seconds)
{
    unsigned long long f0, f1, b0, b1, t0, t1;
    int frames = 0;
    for (int warm = 0; warm < 2; warm++) { glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); quad(0); glFinish(); }
    harness_counters(&f0, &b0, &t0);
    double start = now(), el;
    do {
        if (depth) glClear(GL_DEPTH_BUFFER_BIT);
        for (int l = 0; l < layers; l++) quad(depth ? -0.8f + 0.2f * (float)l : 0.0f);
        glFinish();
        frames++;
    } while ((el = now() - start) < seconds);
    harness_counters(&f1, &b1, &t1);
    const char *hz = getenv("PGL_HIZ"), *th = getenv("PGL_THREADS");
    printf("FILLBENCH case=%s jit=%s hiz=%d threads=%s mpix_s=%.1f shaded_mpix_s=%.1f frames=%d hiz_rejected_blocks_per_frame=%llu\n", name, harness_jit_name(), !(hz && hz[0] == '0'), th ? th : "all",
           (double)frames * layers * W * H / el * 1e-6, (double)(f1 - f0) / el * 1e-6, frames, (b1 - b0) / (unsigned long long)frames + (t1 - t0) / (unsigned long long)frames * 256);
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 0.4;
    if (!harness_init(W, H, 0)) return 1;
    glViewport(0, 0, W, H);
    glDisable(GL_DEPTH_TEST);
    glColor3f(0.8f, 0.5f, 0.2f);
    run("flat", 1, 0, secs);
    static unsigned char tex[64 * 64 * 4];
    for (int i = 0; i < 64 * 64; i++) { tex[i * 4] = (unsigned char)(i * 7); tex[i * 4 + 1] = (unsigned char)(i >> 4); tex[i * 4 + 2] = (unsigned char)(255 - i); tex[i * 4 + 3] = 255; }
    GLuint t;
    glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glEnable(GL_TEXTURE_2D);
    run("textured", 1, 0, secs);
    glDisable(GL_TEXTURE_2D);
    GLuint pa = build(vs_src, arith_fs), pt = build(vs_src, transc_fs);
    glUseProgram(pa); glUniform4f(glGetUniformLocation(pa, "tint"), 0.9f, 0.7f, 0.4f, 1);
    run("arith", 1, 0, secs);
    glUseProgram(pt); glUniform4f(glGetUniformLocation(pt, "tint"), 0.9f, 0.7f, 0.4f, 1);
    run("transc", 1, 0, secs);
    glUseProgram(pa);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS);
    run("overdraw", 8, 1, secs);
    GLenum e = glGetError();
    harness_done();
    return e ? 1 : 0;
}
