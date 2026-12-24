/*
 * gltest_host.h - the demo programs on the build host (-DGLTEST_HOST): the
 * same sources run against Portals GL built for the host
 * (win32/opengl/src + conf/host.c) with an off-screen 640x480 "window", as
 * a benchmark at native speed and for the JIT comparison:
 *
 *   bench-NAME [FRAMES [OUT.ppm]]     prints "GLBENCH NAME frames=.. fps=.. ms=.. jit=.."
 * PGL_JIT=0|sse2|avx2 picks the interpreter or a JIT mode, PGL_THREADS the
 * rasteriser threads. Built by conf/build.sh, run by run.sh.
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <time.h>

int harness_init(int w, int h, int core);
void harness_done(void);
int harness_jit_check(void);
const char *harness_jit_name(void);
void *harness_proc(const char *name);
void harness_counters(unsigned long long *frags, unsigned long long *hiz_blocks, unsigned long long *hiz_tiles);

typedef void *HGLRC; typedef void *HDC; typedef int BOOL;
#define WINAPI
#ifndef APIENTRY
#define APIENTRY
#endif
typedef HGLRC (*PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC, HGLRC, const int *);
typedef const char *(*PFNWGLGETEXTENSIONSSTRINGARBPROC)(HDC);
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 1
#ifndef GLTEST_CORE
#define GLTEST_CORE 0
#endif

static HDC g_dc = (HDC)1;
static int g_w = 640, g_h = 480;
static const char *g_name = "gl";

static void gt_log(const char *fmt, ...)
{
    if (!getenv("GLBENCH_VERBOSE")) return;
    va_list ap;
    va_start(ap, fmt);
    printf("GLTEST %s ", g_name); vprintf(fmt, ap); printf("\n");
    va_end(ap);
}
static double gt_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
static HDC gt_window(const char *name, const char *title) { (void)title; g_name = name; return harness_init(640, 480, GLTEST_CORE) ? g_dc : NULL; }
static HGLRC host_create_attribs(HDC dc, HGLRC share, const int *attribs) { (void)dc; (void)share; (void)attribs; return (HGLRC)1; }
static const char *host_exts(HDC dc) { (void)dc; return "(host)"; }
static inline HGLRC wglCreateContext(HDC dc) { (void)dc; return (HGLRC)1; }
static inline BOOL wglMakeCurrent(HDC dc, HGLRC rc) { (void)dc; (void)rc; return 1; }
static inline BOOL wglDeleteContext(HGLRC rc) { (void)rc; return 1; }
static inline void *wglGetProcAddress(const char *name)
{
    if (!strcmp(name, "wglCreateContextAttribsARB")) return (void *)host_create_attribs;
    if (!strcmp(name, "wglGetExtensionsStringARB")) return (void *)host_exts;
    return harness_proc(name);
}

static int gt_run(int argc, char **argv, void (*draw)(int frame, double t), void (*resized)(int w, int h))
{
    int frames = argc > 1 ? atoi(argv[1]) : 60;
    if (resized) resized(g_w, g_h);
    double tm = 0;
    int measured = 0;
    unsigned long long f0 = 0, f1, hb0 = 0, hb1, ht0 = 0, ht1;
    for (int f = 0; f < frames; f++) {
        if (f == 2) harness_counters(&f0, &hb0, &ht0);
        double t = gt_time();
        draw(f, f * 0.05);
        glFinish();
        if (f >= 2) { tm += gt_time() - t; measured++; }
    }
    GLenum err = glGetError();
    harness_counters(&f1, &hb1, &ht1);
    printf("GLBENCH %s frames=%d fps=%.1f ms=%.2f size=%dx%d jit=%s glerror=0x%04X mpix_s=%.1f frags_frame=%llu hiz_blocks_frame=%llu hiz_tiles_frame=%llu\n", g_name, measured,
           measured && tm > 0 ? measured / tm : 0.0, measured ? tm * 1000.0 / measured : 0.0, g_w, g_h, harness_jit_name(), err,
           tm > 0 ? (double)(f1 - f0) / tm * 1e-6 : 0.0, measured ? (f1 - f0) / measured : 0, measured ? (hb1 - hb0) / measured : 0, measured ? (ht1 - ht0) / measured : 0);
    if (argc > 2) {
        unsigned char *px = malloc((size_t)g_w * g_h * 4);
        glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
        FILE *fp = fopen(argv[2], "wb");
        if (fp) { fprintf(fp, "P6\n%d %d\n255\n", g_w, g_h); for (int y = g_h - 1; y >= 0; y--) for (int x = 0; x < g_w; x++) fwrite(px + (y * g_w + x) * 4, 1, 3, fp); fclose(fp); }
        free(px);
    }
    int bad = harness_jit_check();
    harness_done();
    return err || bad ? 1 : 0;
}
#define gt_run(argc, argv, draw, resized) do { int gt_rc = (gt_run)(argc, argv, draw, resized); if (gt_rc) return gt_rc; } while (0)

/* GLU: the functions of win32/opengl/glu/glu.c the demos use (that file is a Windows DLL) */
static inline void gluPerspective(double fovy, double aspect, double zn, double zf) { double t = zn * tan(fovy * 3.14159265358979323846 / 360.0); glFrustum(-t * aspect, t * aspect, -t, t, zn, zf); }
static inline void gluLookAt(double ex, double ey, double ez, double cx, double cy, double cz, double ux, double uy, double uz)
{
    double f[3] = { cx - ex, cy - ey, cz - ez }, l = sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    f[0] /= l; f[1] /= l; f[2] /= l;
    double s[3] = { f[1] * uz - f[2] * uy, f[2] * ux - f[0] * uz, f[0] * uy - f[1] * ux };
    l = sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    s[0] /= l; s[1] /= l; s[2] /= l;
    double u[3] = { s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0] };
    double m[16] = { s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0, 0, 0, 0, 1 };
    glMultMatrixd(m);
    glTranslated(-ex, -ey, -ez);
}
static inline int gluBuild2DMipmaps(GLenum target, GLint ifmt, GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *data)
{
    /* RGB / RGBA bytes, power-of-two sizes: box filter, as glu.c does */
    int comps = fmt == GL_RGBA ? 4 : 3, lv = 0;
    unsigned char *cur = malloc((size_t)w * h * comps);
    memcpy(cur, data, (size_t)w * h * comps);
    for (;;) {
        glTexImage2D(target, lv, ifmt, w, h, 0, fmt, type, cur);
        if (w == 1 && h == 1) break;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        unsigned char *n = malloc((size_t)nw * nh * comps);
        for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) for (int c = 0; c < comps; c++) {
            int x0 = x * w / nw, y0 = y * h / nh, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
            n[(y * nw + x) * comps + c] = (unsigned char)((cur[(y0 * w + x0) * comps + c] + cur[(y0 * w + x1) * comps + c] + cur[(y1 * w + x0) * comps + c] + cur[(y1 * w + x1) * comps + c] + 2) / 4);
        }
        free(cur); cur = n; w = nw; h = nh; lv++;
    }
    free(cur);
    return 0;
}
