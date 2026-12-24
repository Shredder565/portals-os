/*
 * gltest.h - what the three OpenGL demo programs share: a 640x480 window
 * with a pixel format, the message pump, timing, and the "GLTEST ..." lines
 * tests/opengl/gl-test.py reads on the serial console.
 *
 *   NAME.exe [FRAMES [HOLD_SECONDS [base]]]
 * renders FRAMES frames as fast as it can (swap interval 0), prints the
 * frame rate, keeps the last frame on screen for HOLD_SECONDS (the test
 * takes its screenshot then) and exits. Without arguments it runs until the
 * window is closed, with vertical sync. "base" turns off what graphics
 * milestone 2 added to the software backend (PGL_JIT=0: the IR interpreter,
 * PGL_HIZ=0: no hierarchical depth, PGL_SHARE=0: SwapBuffers copies,
 * PGL_TEXFIX=0 / PGL_ZFIX=0: texture filtering and depth in float) and
 * reports as NAME-base: the before / after of the frame rates, measured in
 * the same boot.
 */
#ifdef GLTEST_HOST
#include "gltest_host.h"
#else
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <stdarg.h>

static HWND g_wnd;
static HDC g_dc;
static int g_w = 640, g_h = 480, g_quit, g_resized;
static const char *g_name = "gl";

static LRESULT CALLBACK gt_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_SIZE: if (LOWORD(lp) && HIWORD(lp)) { g_w = LOWORD(lp); g_h = HIWORD(lp); g_resized = 1; } return 0;
    case WM_CLOSE: g_quit = 1; return 0;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) g_quit = 1; return 0;
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcA(h, m, wp, lp);
}
static void gt_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("GLTEST %s ", g_name);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
static void gt_pump(void) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { if (m.message == WM_QUIT) g_quit = 1; TranslateMessage(&m); DispatchMessageA(&m); } }
static double gt_time(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }

/* window + pixel format; returns the DC (no context yet) */
static HDC gt_window(const char *name, const char *title)
{
    g_name = name;
    if (strstr(GetCommandLineA(), " base")) {        /* before the first GL call: opengl32.dll reads these when it starts its driver */
        static char base_name[32];
        snprintf(base_name, sizeof base_name, "%s-base", name);
        g_name = base_name;
        SetEnvironmentVariableA("PGL_JIT", "0"); SetEnvironmentVariableA("PGL_HIZ", "0"); SetEnvironmentVariableA("PGL_SHARE", "0"); SetEnvironmentVariableA("PGL_TEXFIX", "0"); SetEnvironmentVariableA("PGL_ZFIX", "0");
        _putenv("PGL_JIT=0"); _putenv("PGL_HIZ=0"); _putenv("PGL_SHARE=0"); _putenv("PGL_TEXFIX=0"); _putenv("PGL_ZFIX=0");
    }
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.style = CS_OWNDC; wc.lpfnWndProc = gt_proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "PortalsGLTest";
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    if (!RegisterClassA(&wc)) { gt_log("FAIL RegisterClass"); return NULL; }
    RECT r = { 0, 0, 640, 480 };
    DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExA(0, "PortalsGLTest", title, style, 60, 40, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!g_wnd) { gt_log("FAIL CreateWindow"); return NULL; }
    g_dc = GetDC(g_wnd);
    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd; pfd.nVersion = 1; pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32; pfd.cDepthBits = 24; pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(g_dc, &pfd);
    if (!pf || !SetPixelFormat(g_dc, pf, &pfd)) { gt_log("FAIL pixel format (%d, error %lu)", pf, GetLastError()); return NULL; }
    PIXELFORMATDESCRIPTOR got;
    int n = DescribePixelFormat(g_dc, pf, sizeof got, &got);
    gt_log("pixelformat %d of %d: color %d depth %d stencil %d double %d", pf, n, got.cColorBits, got.cDepthBits, got.cStencilBits, (got.dwFlags & PFD_DOUBLEBUFFER) != 0);
    ShowWindow(g_wnd, SW_SHOW);
    gt_pump();
    return g_dc;
}

/* the frame loop: draw(frame, seconds) is called per frame */
static int gt_run(int argc, char **argv, void (*draw)(int frame, double t), void (*resized)(int w, int h))
{
    int frames = argc > 1 ? atoi(argv[1]) : 0, hold = argc > 2 ? atoi(argv[2]) : 5;
    BOOL (WINAPI *swap_interval)(int) = (BOOL (WINAPI *)(int))wglGetProcAddress("wglSwapIntervalEXT");
    if (swap_interval) swap_interval(frames ? 0 : 1);
    gt_log("renderer \"%s\" version \"%s\" swap_control %d", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), swap_interval != NULL);
    RECT rc;
    GetClientRect(g_wnd, &rc);
    g_w = rc.right; g_h = rc.bottom;
    if (resized) resized(g_w, g_h);
    g_resized = 0;
    double t0 = gt_time(), tm = 0, best = 1e9;
    int measured = 0, f = 0, w0 = g_w, h0 = g_h;
    for (; !g_quit && (!frames || f < frames); f++) {
        gt_pump();
        if (g_resized) { g_resized = 0; if (resized) resized(g_w, g_h); gt_log("resized client=%dx%d", g_w, g_h); }
        double t = gt_time();
        draw(f, frames ? f * 0.05 : t - t0);
        SwapBuffers(g_dc);
        if (f >= 2 && g_w == w0 && g_h == h0) { double dt = gt_time() - t; tm += dt; measured++; if (dt < best) best = dt; }      /* the first frames compile shaders and build mipmaps */
        if (frames && (f % 10) == 9) gt_log("frame %d", f + 1);
        /* half way: a smaller window, to check that the buffers follow */
        if (frames && f == frames * 3 / 4) {
            RECT r = { 0, 0, 480, 360 };
            AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(g_wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        }
    }
    GLenum err = glGetError();
    GLint vp[4];
    glGetIntegerv(GL_VIEWPORT, vp);
    if (frames) {
        /* best: the fastest frame - on a build host whose CPUs are shared, the mean says more about the neighbours than about us */
        gt_log("done frames=%d fps=%.2f ms=%.1f size=%dx%d final=%dx%d viewport=%dx%d glerror=0x%04X best_ms=%.1f", measured, measured && tm > 0 ? measured / tm : 0.0,
               measured ? tm * 1000.0 / measured : 0.0, w0, h0, g_w, g_h, (int)vp[2], (int)vp[3], err, measured ? best * 1000.0 : 0.0);
        /* how the frames reached the compositor (Portals: gdi32's GdiSurfaceStats; elsewhere there is no such export) */
        DWORD (WINAPI *stats)(int) = (DWORD (WINAPI *)(int))(void *)GetProcAddress(GetModuleHandleA("gdi32.dll"), "GdiSurfaceStats");
        if (stats) gt_log("present flips=%lu copies=%lu", (unsigned long)stats(0), (unsigned long)stats(1));
        double end = gt_time() + hold;
        while (!g_quit && gt_time() < end) { gt_pump(); Sleep(50); }
    }
    return 0;
}
#endif
