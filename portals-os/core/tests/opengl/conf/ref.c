/* ref.c - the reference: Mesa (llvmpipe) through EGL on the surfaceless platform, a pbuffer as the window. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static EGLDisplay dpy;
static EGLSurface surf;
static EGLContext ectx;

int harness_init(int w, int h, int core)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    dpy = gpd ? gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
    int ma, mi, n = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &ma, &mi)) { fprintf(stderr, "ref: no EGL surfaceless display\n"); return 0; }
    EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24,
                    EGL_STENCIL_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
    EGLConfig cfg;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || n < 1) { fprintf(stderr, "ref: no EGL config\n"); return 0; }
    eglBindAPI(EGL_OPENGL_API);
    EGLint sa[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    surf = eglCreatePbufferSurface(dpy, cfg, sa);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK,
                    core ? EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT : EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    ectx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
    if (!ectx || !eglMakeCurrent(dpy, surf, surf, ectx)) { fprintf(stderr, "ref: no GL context\n"); return 0; }
    return 1;
}
void harness_done(void) { eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); eglDestroyContext(dpy, ectx); eglDestroySurface(dpy, surf); eglTerminate(dpy); }
void harness_stats(void) { }
int harness_jit_check(void) { return 0; }
