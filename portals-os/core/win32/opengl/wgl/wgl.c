/*
 * wgl.c - the Windows side of opengl32.dll: pixel formats, contexts, the
 * window's buffers, SwapBuffers, wglGetProcAddress and the WGL extensions
 * (WGL_ARB_create_context(_profile), WGL_ARB_pixel_format,
 * WGL_ARB_extensions_string, WGL_EXT_swap_control).
 *
 * gdi32's ChoosePixelFormat / SetPixelFormat / DescribePixelFormat /
 * GetPixelFormat / SwapBuffers forward to the wgl* functions here, as on
 * Windows. A window's pixel format and its back buffer (driver images:
 * BGRA8 colour, D24S8 depth/stencil, row 0 at the bottom like a bottom-up
 * DIB) are kept per HWND in this process. SwapBuffers hands the colour
 * image to the window with SetDIBitsToDevice: the kernel copies it into
 * the window's surface and marks it dirty, the compositor shows it on its
 * next frame (at most 60 a second). With a swap interval the call then
 * sleeps to the next multiple of 1/60 s since the previous swap, the pace
 * of the compositor's frame clock; under emulation frames take longer
 * than that and nothing is waited for.
 */
#define WINGDIAPI                 /* the wgl* functions are defined here, not imported */
#include <windows.h>
#include "gl_ctx.h"

#define MAX_WINDOWS 32
typedef struct wsurf {
    HWND hwnd; HDC memdc_key;
    int pf;
    drv_image *color, *depth;
    int w, h;
    u64 last_swap_us;
    u64 frames;
} wsurf;

typedef struct wctx { gl_context *gl; wsurf *draw; HDC hdc; } wctx;

static pgl_driver *g_drv;
static wsurf g_surf[MAX_WINDOWS];
static DWORD g_tls = TLS_OUT_OF_INDEXES, g_tls_w = TLS_OUT_OF_INDEXES;
static plat_mutex g_lock;
static int g_swap_interval = 1;

gl_context *pgl_get_current(void) { return (gl_context *)TlsGetValue(g_tls); }
void pgl_set_current(gl_context *c) { TlsSetValue(g_tls, c); }
static wctx *cur_w(void) { return (wctx *)TlsGetValue(g_tls_w); }

/* ---- pixel formats: 1 double-buffered, 2 single-buffered; both RGBA8 + D24 + S8 ---- */
#define NUM_PF 2
static void fill_pfd(int fmt, PIXELFORMATDESCRIPTOR *p)
{
    memset(p, 0, sizeof *p);
    p->nSize = sizeof *p; p->nVersion = 1;
    p->dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | (fmt == 1 ? PFD_DOUBLEBUFFER | PFD_SWAP_COPY : 0);
    p->iPixelType = PFD_TYPE_RGBA;
    p->cColorBits = 32; p->cRedBits = 8; p->cRedShift = 16; p->cGreenBits = 8; p->cGreenShift = 8; p->cBlueBits = 8; p->cBlueShift = 0;
    p->cAlphaBits = 8; p->cAlphaShift = 24; p->cDepthBits = 24; p->cStencilBits = 8; p->iLayerType = PFD_MAIN_PLANE;
}

static wsurf *surf_for(HDC hdc, int create)
{
    HWND hwnd = WindowFromDC(hdc);
    wsurf *free_slot = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        wsurf *s = &g_surf[i];
        if (s->pf && ((hwnd && s->hwnd == hwnd) || (!hwnd && s->memdc_key == hdc))) return s;
        if (!s->pf && !free_slot) free_slot = s;
        if (s->pf && s->hwnd && !IsWindow(s->hwnd) && !free_slot) {       /* the window is gone: reuse */
            if (g_drv) { if (s->color) g_drv->image_destroy(g_drv, s->color); if (s->depth) g_drv->image_destroy(g_drv, s->depth); }
            memset(s, 0, sizeof *s);
            free_slot = s;
        }
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->hwnd = hwnd; free_slot->memdc_key = hwnd ? NULL : hdc;
    return free_slot;
}

int WINAPI wglChoosePixelFormat(HDC hdc, const PIXELFORMATDESCRIPTOR *p)
{
    (void)hdc;
    if (!p) return 0;
    if (p->iPixelType != PFD_TYPE_RGBA) return 0;
    if (p->dwFlags & PFD_DOUBLEBUFFER_DONTCARE) return 1;
    return (p->dwFlags & PFD_DOUBLEBUFFER) ? 1 : 2;
}
int WINAPI wglDescribePixelFormat(HDC hdc, int fmt, UINT size, PIXELFORMATDESCRIPTOR *p)
{
    (void)hdc;
    if (!p) return NUM_PF;
    if (fmt < 1 || fmt > NUM_PF || size < sizeof *p) return 0;
    fill_pfd(fmt, p);
    return NUM_PF;
}
int WINAPI wglGetPixelFormat(HDC hdc) { wsurf *s = surf_for(hdc, 0); return s ? s->pf : 0; }
BOOL WINAPI wglSetPixelFormat(HDC hdc, int fmt, const PIXELFORMATDESCRIPTOR *p)
{
    (void)p;
    if (fmt < 1 || fmt > NUM_PF) { SetLastError(ERROR_INVALID_PIXEL_FORMAT); return FALSE; }
    plat_lock(&g_lock);
    wsurf *s = surf_for(hdc, 0);
    if (s) { plat_unlock(&g_lock); if (s->pf == fmt) return TRUE; SetLastError(ERROR_INVALID_PIXEL_FORMAT); return FALSE; }   /* can be set once */
    s = surf_for(hdc, 1);
    if (s) s->pf = fmt;
    plat_unlock(&g_lock);
    return s != NULL;
}

/* the window's buffers follow its client area */
static int surf_resize(wsurf *s)
{
    int w = 1, h = 1;
    if (s->hwnd) {
        RECT rc;
        if (!GetClientRect(s->hwnd, &rc)) return 0;
        w = rc.right - rc.left; h = rc.bottom - rc.top;
    } else { w = s->w ? s->w : 1; h = s->h ? s->h : 1; }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > 8192) w = 8192;
    if (h > 8192) h = 8192;
    if (s->color && s->w == w && s->h == h) return 0;
    drv_image *nc = g_drv->image_create(g_drv, w, h, PGL_FMT_BGRA8), *nd = g_drv->image_create(g_drv, w, h, PGL_FMT_D24S8);
    if (!nc || !nd) { if (nc) g_drv->image_destroy(g_drv, nc); if (nd) g_drv->image_destroy(g_drv, nd); return 0; }
    if (s->color) g_drv->image_destroy(g_drv, s->color);
    if (s->depth) g_drv->image_destroy(g_drv, s->depth);
    s->color = nc; s->depth = nd; s->w = w; s->h = h;
    return 1;
}

static void present(wsurf *s, HDC hdc)
{
    if (!s || !s->color) return;
    u32 *px = g_drv->image_map ? g_drv->image_map(g_drv, s->color) : NULL;
    u32 *tmp = NULL;
    if (!px) {                                      /* a backend without mappable images: read it back */
        tmp = malloc((size_t)s->w * s->h * 4);
        if (!tmp) return;
        g_drv->image_read(g_drv, s->color, 0, 0, s->w, s->h, tmp, s->w);
        px = tmp;
    }
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = s->w; bi.bmiHeader.biHeight = s->h;   /* bottom-up: row 0 is the bottom line */
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = hdc;
    if (!dc && s->hwnd) dc = GetDC(s->hwnd);
    if (dc) SetDIBitsToDevice(dc, 0, 0, (DWORD)s->w, (DWORD)s->h, 0, 0, 0, (UINT)s->h, px, &bi, DIB_RGB_COLORS);
    if (!hdc && dc) ReleaseDC(s->hwnd, dc);
    free(tmp);
}

static void bind_window(wctx *w)
{
    wsurf *s = w->draw;
    if (!s) return;
    surf_resize(s);
    pgl_set_window(w->gl, s->color, s->depth, s->w, s->h, s->pf == 1);
}
static void on_viewport(gl_context *c)
{
    wctx *w = c->winsys;
    if (w && w->draw && w->draw->hwnd && surf_resize(w->draw)) pgl_set_window(c, w->draw->color, w->draw->depth, w->draw->w, w->draw->h, w->draw->pf == 1);
}
static void present_front(gl_context *c)
{
    wctx *w = c->winsys;
    if (w && w->draw) present(w->draw, NULL);
}

static int ensure_driver(void)
{
    if (g_tls == TLS_OUT_OF_INDEXES) { g_tls = TlsAlloc(); g_tls_w = TlsAlloc(); }
    if (!g_drv) g_drv = sw_driver_create();
    return g_drv != NULL && g_tls != TLS_OUT_OF_INDEXES;
}

static HGLRC create_context(HDC hdc, HGLRC share, int major, int minor, int core)
{
    plat_lock(&g_lock);
    if (!ensure_driver()) { plat_unlock(&g_lock); return NULL; }
    wsurf *s = surf_for(hdc, 0);
    plat_unlock(&g_lock);
    if (!s) { SetLastError(ERROR_INVALID_PIXEL_FORMAT); return NULL; }
    wctx *w = pgl_zalloc(sizeof *w);
    w->gl = pgl_context_create(g_drv, share ? ((wctx *)share)->gl : NULL, core, major, minor);
    w->gl->winsys = w; w->gl->on_viewport = on_viewport; w->gl->present_front = present_front;
    w->gl->swap_interval = g_swap_interval;
    return (HGLRC)w;
}
HGLRC WINAPI wglCreateContext(HDC hdc) { return create_context(hdc, NULL, 2, 1, 0); }
HGLRC WINAPI wglCreateLayerContext(HDC hdc, int plane) { return plane ? NULL : wglCreateContext(hdc); }
HGLRC WINAPI wglCreateContextAttribsARB(HDC hdc, HGLRC share, const int *attribs)
{
    int major = 1, minor = 0, profile = 0x1 /* WGL_CONTEXT_CORE_PROFILE_BIT_ARB */, have_profile = 0;
    for (const int *a = attribs; a && a[0]; a += 2) {
        switch (a[0]) {
        case 0x2091: major = a[1]; break;                 /* WGL_CONTEXT_MAJOR_VERSION_ARB */
        case 0x2092: minor = a[1]; break;                 /* WGL_CONTEXT_MINOR_VERSION_ARB */
        case 0x9126: profile = a[1]; have_profile = 1; break;   /* WGL_CONTEXT_PROFILE_MASK_ARB */
        case 0x2094: case 0x2093: break;                  /* flags, layer plane */
        default: SetLastError(0xC0072095u); return NULL;  /* ERROR_INVALID_VERSION_ARB-style: unknown attribute */
        }
    }
    if (major > 3 || (major == 3 && minor > 3) || major < 1) { SetLastError(0xC0072095u); return NULL; }     /* ERROR_INVALID_VERSION_ARB */
    (void)have_profile;
    int core = (major == 3 && minor >= 2) && (profile & 0x1) && !(profile & 0x2);
    return create_context(hdc, share, major >= 3 ? 3 : 2, major >= 3 ? 3 : 1, core);
}

BOOL WINAPI wglMakeCurrent(HDC hdc, HGLRC rc)
{
    if (!ensure_driver()) return FALSE;
    wctx *w = (wctx *)rc, *old = cur_w();
    if (!w) {
        if (old) { pgl_make_current(NULL); TlsSetValue(g_tls_w, NULL); }
        return TRUE;
    }
    plat_lock(&g_lock);
    wsurf *s = surf_for(hdc, 0);
    plat_unlock(&g_lock);
    if (!s) { SetLastError(ERROR_INVALID_PIXEL_FORMAT); return FALSE; }
    pgl_make_current(w->gl);
    TlsSetValue(g_tls_w, w);
    w->draw = s; w->hdc = hdc;
    bind_window(w);
    return TRUE;
}
BOOL WINAPI wglDeleteContext(HGLRC rc)
{
    wctx *w = (wctx *)rc;
    if (!w) return FALSE;
    if (cur_w() == w) { pgl_make_current(NULL); TlsSetValue(g_tls_w, NULL); }
    pgl_context_destroy(w->gl);
    free(w);
    return TRUE;
}
HGLRC WINAPI wglGetCurrentContext(void) { return g_tls == TLS_OUT_OF_INDEXES ? NULL : (HGLRC)cur_w(); }
HDC WINAPI wglGetCurrentDC(void) { wctx *w = g_tls == TLS_OUT_OF_INDEXES ? NULL : cur_w(); return w ? w->hdc : NULL; }
BOOL WINAPI wglShareLists(HGLRC a, HGLRC b) { if (!a || !b) return FALSE; pgl_share(((wctx *)a)->gl, ((wctx *)b)->gl); return TRUE; }
BOOL WINAPI wglCopyContext(HGLRC src, HGLRC dst, UINT mask) { (void)src; (void)dst; (void)mask; return FALSE; }

BOOL WINAPI wglSwapBuffers(HDC hdc)
{
    if (!g_drv) return FALSE;
    wsurf *s = surf_for(hdc, 0);
    if (!s) return FALSE;
    wctx *w = cur_w();
    if (w && w->draw == s) w->gl->drv->flush(w->gl->drv); else g_drv->flush(g_drv);
    if (s->pf == 1) present(s, hdc);
    s->frames++;
    int interval = w ? w->gl->swap_interval : g_swap_interval;
    u64 now = plat_usec();
    if (interval > 0 && s->last_swap_us) {
        u64 target = s->last_swap_us + (u64)interval * 16667u;
        if (now < target && target - now < 200000u) { Sleep((DWORD)((target - now + 999u) / 1000u)); now = plat_usec(); }
    }
    s->last_swap_us = now;
    /* the window may have been resized: the next frame gets buffers of the new size */
    if (w && w->draw == s && s->hwnd && surf_resize(s)) pgl_set_window(w->gl, s->color, s->depth, s->w, s->h, s->pf == 1);
    return TRUE;
}
BOOL WINAPI wglSwapLayerBuffers(HDC hdc, UINT planes) { (void)planes; return wglSwapBuffers(hdc); }
BOOL WINAPI wglUseFontBitmapsA(HDC hdc, DWORD first, DWORD count, DWORD base) { (void)hdc; (void)first; (void)count; (void)base; return FALSE; }
BOOL WINAPI wglUseFontBitmapsW(HDC hdc, DWORD first, DWORD count, DWORD base) { (void)hdc; (void)first; (void)count; (void)base; return FALSE; }
BOOL WINAPI wglDescribeLayerPlane(HDC hdc, int fmt, int plane, UINT size, LPLAYERPLANEDESCRIPTOR out) { (void)hdc; (void)fmt; (void)plane; (void)size; (void)out; return FALSE; }
int WINAPI wglSetLayerPaletteEntries(HDC hdc, int plane, int start, int n, const COLORREF *c) { (void)hdc; (void)plane; (void)start; (void)n; (void)c; return 0; }
int WINAPI wglGetLayerPaletteEntries(HDC hdc, int plane, int start, int n, COLORREF *c) { (void)hdc; (void)plane; (void)start; (void)n; (void)c; return 0; }
BOOL WINAPI wglRealizeLayerPalette(HDC hdc, int plane, BOOL realize) { (void)hdc; (void)plane; (void)realize; return FALSE; }

/* ---- WGL extensions ---- */
static const char wgl_ext[] = "WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_ARB_create_context WGL_ARB_create_context_profile WGL_ARB_pixel_format WGL_EXT_swap_control";
const char *WINAPI wglGetExtensionsStringARB(HDC hdc) { (void)hdc; return wgl_ext; }
const char *WINAPI wglGetExtensionsStringEXT(void) { return wgl_ext; }
BOOL WINAPI wglSwapIntervalEXT(int interval)
{
    if (interval < 0) return FALSE;
    g_swap_interval = interval;
    wctx *w = g_tls == TLS_OUT_OF_INDEXES ? NULL : cur_w();
    if (w) w->gl->swap_interval = interval;
    return TRUE;
}
int WINAPI wglGetSwapIntervalEXT(void) { wctx *w = g_tls == TLS_OUT_OF_INDEXES ? NULL : cur_w(); return w ? w->gl->swap_interval : g_swap_interval; }

static int pf_attrib(int fmt, int attr, int *v)
{
    switch (attr) {
    case 0x2000: *v = NUM_PF; break;                      /* WGL_NUMBER_PIXEL_FORMATS_ARB */
    case 0x2001: *v = 1; break;                           /* DRAW_TO_WINDOW */
    case 0x2002: *v = 0; break;                           /* DRAW_TO_BITMAP */
    case 0x2003: *v = 0x2027; break;                      /* ACCELERATION: FULL */
    case 0x2004: case 0x2005: case 0x2006: *v = 0; break; /* palette, GDI */
    case 0x2007: *v = 0x2029; break;                      /* SWAP_METHOD: COPY */
    case 0x2008: case 0x2009: *v = 0; break;              /* overlays */
    case 0x200A: *v = 0; break;                           /* TRANSPARENT */
    case 0x200C: case 0x200D: case 0x200E: case 0x200F: *v = 0; break;
    case 0x2010: *v = 1; break;                           /* SUPPORT_OPENGL */
    case 0x2011: *v = fmt == 1; break;                    /* DOUBLE_BUFFER */
    case 0x2012: *v = 0; break;                           /* STEREO */
    case 0x2013: *v = 0x202B; break;                      /* PIXEL_TYPE: RGBA */
    case 0x2014: *v = 32; break;                          /* COLOR_BITS */
    case 0x2015: case 0x2017: case 0x2019: case 0x201B: *v = 8; break;
    case 0x2016: *v = 16; break;
    case 0x2018: *v = 8; break;
    case 0x201A: *v = 0; break;
    case 0x201C: *v = 24; break;
    case 0x201D: case 0x201E: case 0x201F: case 0x2020: case 0x2021: *v = 0; break;   /* accum */
    case 0x2022: *v = 24; break;                          /* DEPTH_BITS */
    case 0x2023: *v = 8; break;                           /* STENCIL_BITS */
    case 0x2024: *v = 0; break;                           /* AUX_BUFFERS */
    case 0x2041: case 0x2042: *v = 0; break;              /* SAMPLE_BUFFERS, SAMPLES */
    case 0x20A9: *v = 0; break;                           /* FRAMEBUFFER_SRGB_CAPABLE */
    default: return 0;
    }
    return 1;
}
BOOL WINAPI wglGetPixelFormatAttribivARB(HDC hdc, int fmt, int plane, UINT n, const int *attrs, int *values)
{
    (void)hdc; (void)plane;
    for (UINT i = 0; i < n; i++) {
        if (attrs[i] != 0x2000 && (fmt < 1 || fmt > NUM_PF)) return FALSE;
        if (!pf_attrib(fmt, attrs[i], &values[i])) return FALSE;
    }
    return TRUE;
}
BOOL WINAPI wglGetPixelFormatAttribfvARB(HDC hdc, int fmt, int plane, UINT n, const int *attrs, FLOAT *values)
{
    for (UINT i = 0; i < n; i++) { int v; if (!wglGetPixelFormatAttribivARB(hdc, fmt, plane, 1, &attrs[i], &v)) return FALSE; values[i] = (FLOAT)v; }
    return TRUE;
}
BOOL WINAPI wglChoosePixelFormatARB(HDC hdc, const int *ia, const FLOAT *fa, UINT max, int *formats, UINT *count)
{
    (void)hdc; (void)fa;
    UINT n = 0;
    for (int fmt = 1; fmt <= NUM_PF; fmt++) {
        int ok = 1;
        for (const int *a = ia; a && a[0] && ok; a += 2) {
            int v;
            if (!pf_attrib(fmt, a[0], &v)) continue;            /* attributes we do not know do not exclude a format */
            switch (a[0]) {
            case 0x2014: case 0x2015: case 0x2017: case 0x2019: case 0x201B: case 0x2022: case 0x2023: case 0x2024: case 0x2042: case 0x2041:
                if (a[0] == 0x2041 || a[0] == 0x2042) { if (a[1] > 1) ok = 0; }
                else if (v < a[1]) ok = 0;                      /* at least */
                break;
            case 0x2003: case 0x2007: break;                    /* acceleration, swap method: any */
            default: if (v != a[1]) ok = 0;
            }
        }
        if (ok) { if (n < max && formats) formats[n] = fmt; n++; }
    }
    if (count) *count = n;
    return TRUE;
}

static const struct { const char *name; void *fn; } procs[] = {
#include "gl_procs.inc"
    { "wglGetExtensionsStringARB", (void *)wglGetExtensionsStringARB }, { "wglGetExtensionsStringEXT", (void *)wglGetExtensionsStringEXT },
    { "wglCreateContextAttribsARB", (void *)wglCreateContextAttribsARB }, { "wglSwapIntervalEXT", (void *)wglSwapIntervalEXT },
    { "wglGetSwapIntervalEXT", (void *)wglGetSwapIntervalEXT }, { "wglChoosePixelFormatARB", (void *)wglChoosePixelFormatARB },
    { "wglGetPixelFormatAttribivARB", (void *)wglGetPixelFormatAttribivARB }, { "wglGetPixelFormatAttribfvARB", (void *)wglGetPixelFormatAttribfvARB },
};
static void *find_proc(const char *name)
{
    int lo = 0, hi = (int)(sizeof procs / sizeof procs[0]) - 8;          /* the GL names are sorted */
    while (lo < hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, procs[mid].name);
        if (!c) return procs[mid].fn;
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    for (size_t i = sizeof procs / sizeof procs[0] - 8; i < sizeof procs / sizeof procs[0]; i++) if (!strcmp(name, procs[i].name)) return procs[i].fn;
    return NULL;
}
PROC WINAPI wglGetProcAddress(LPCSTR name)
{
    if (!name) return NULL;
    void *p = find_proc(name);
    if (!p) {
        /* glFooARB / glFooEXT are the same functions as glFoo here */
        size_t n = strlen(name);
        char base[96];
        if (n > 3 && n < sizeof base && (!strcmp(name + n - 3, "ARB") || !strcmp(name + n - 3, "EXT"))) {
            memcpy(base, name, n - 3); base[n - 3] = 0;
            p = find_proc(base);
        }
    }
    return (PROC)p;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) { g_tls = TlsAlloc(); g_tls_w = TlsAlloc(); }
    return TRUE;
}
