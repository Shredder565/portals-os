/*
 * d3dtest.h - what the Direct3D demo programs share: a 640x480 window, the
 * message pump, timing, and the "D3DTEST ..." lines tests/d3d/d3d-test.py
 * reads on the serial console.
 *
 *   NAME.exe [FRAMES [HOLD_SECONDS]]
 * renders FRAMES frames as fast as it can (presentation interval 0), prints
 * the frame rate, keeps the last frame on screen for HOLD_SECONDS (the test
 * takes its screenshot then) and exits. Without arguments it runs until the
 * window is closed, with vertical sync.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>

static HWND g_wnd;
static int g_quit;
static const char *g_name = "d3d";

static LRESULT CALLBACK dt_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CLOSE: g_quit = 1; return 0;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) g_quit = 1; return 0;
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcA(h, m, wp, lp);
}
static void dt_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("D3DTEST %s ", g_name);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}
static void dt_pump(void) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { if (m.message == WM_QUIT) g_quit = 1; TranslateMessage(&m); DispatchMessageA(&m); } }
static double dt_time(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
static HWND dt_window(const char *name, const char *title)
{
    g_name = name;
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = dt_proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "PortalsD3DTest"; wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    if (!RegisterClassA(&wc)) { dt_log("FAIL RegisterClass"); return NULL; }
    RECT r = { 0, 0, 640, 480 };
    DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExA(0, "PortalsD3DTest", title, style, 60, 40, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!g_wnd) { dt_log("FAIL CreateWindow"); return NULL; }
    ShowWindow(g_wnd, SW_SHOW);
    dt_pump();
    return g_wnd;
}
/* the frame loop: frame(index, seconds) draws and presents one frame */
static int dt_run(int argc, char **argv, void (*frame)(int f, double t))
{
    int frames = argc > 1 ? atoi(argv[1]) : 0, hold = argc > 2 ? atoi(argv[2]) : 5, measured = 0, f = 0;
    RECT rc;
    GetClientRect(g_wnd, &rc);
    double t0 = dt_time(), tm = 0, best = 1e9;
    for (; !g_quit && (!frames || f < frames); f++) {
        dt_pump();
        double t = dt_time();
        frame(f, frames ? f * 0.05 : t - t0);
        if (f >= 2) { double d = dt_time() - t; tm += d; measured++; if (d < best) best = d; }      /* the first frames translate shaders and build mipmaps */
        if (frames && (f % 10) == 9) dt_log("frame %d", f + 1);
    }
    if (frames) {
        dt_log("done frames=%d fps=%.2f ms=%.1f size=%ldx%ld best_ms=%.1f", measured, measured && tm > 0 ? measured / tm : 0.0, measured ? tm * 1000.0 / measured : 0.0, (long)rc.right, (long)rc.bottom, measured ? best * 1000.0 : 0.0);
        /* how the frames reached the compositor (Portals: gdi32's GdiSurfaceStats) */
        DWORD (WINAPI *stats)(int) = (DWORD (WINAPI *)(int))(void *)GetProcAddress(GetModuleHandleA("gdi32.dll"), "GdiSurfaceStats");
        if (stats) dt_log("present flips=%lu copies=%lu", (unsigned long)stats(0), (unsigned long)stats(1));
        double end = dt_time() + hold;
        while (!g_quit && dt_time() < end) { dt_pump(); Sleep(50); }
    }
    return 0;
}
