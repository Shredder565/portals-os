/*
 * winchain.h - a window's colour buffers for opengl32.dll (wgl.c), d3d9.dll
 * and dxgi.dll: how a finished frame gets to the compositor.
 *
 * On Portals Core the buffers are "shared window surfaces" (win32/gui
 * kernel/share.c, gdi32's GdiSurfaceCreate / GdiSurfaceFlip /
 * GdiSurfaceFree): two buffers of the client area's size that the kernel
 * owns and maps into this process. The driver renders into one
 * (pgl_driver.image_wrap), a present flips: the compositor reads the frame
 * where it was rendered, nothing is copied, and the next frame goes to the
 * other buffer (so a back buffer holds the frame before the last one after
 * a present: "exchange" semantics; winchain_present(copy = 1) keeps the
 * contents instead, at the price of the copy).
 *
 * Where gdi32 has no GdiSurface* (Wine on the build host: the tests) or the
 * driver cannot wrap memory or PGL_SHARE=0 is set, there is one ordinary
 * driver image and a present is SetDIBitsToDevice / StretchDIBits as before.
 *
 * Header-only (static functions), Windows only.
 */
#ifndef PGL_WINCHAIN_H
#define PGL_WINCHAIN_H

#include <windows.h>
#include "drv.h"

typedef struct pgl_winchain {
    HWND hwnd;
    int w, h, back, shared;
    drv_image *img[2];           /* shared: both; else img[0] */
    void *mem[2];
    unsigned long long flips, copies;
} pgl_winchain;

typedef void *(WINAPI *pgl_sf_create_fn)(HWND, int, int, int);
typedef int (WINAPI *pgl_sf_flip_fn)(HWND, int, DWORD);
typedef BOOL (WINAPI *pgl_sf_free_fn)(void *);
static pgl_sf_create_fn pgl_sf_create; static pgl_sf_flip_fn pgl_sf_flip; static pgl_sf_free_fn pgl_sf_free;
static int pgl_sf_state;         /* 0 not looked up, 1 there, -1 not there */

PGL_UNUSED static int winchain_can_share(pgl_driver *drv)
{
    if (!pgl_sf_state) {
        HMODULE g = GetModuleHandleA("gdi32.dll");
        const char *off = getenv("PGL_SHARE");
        pgl_sf_create = g ? (pgl_sf_create_fn)(void *)GetProcAddress(g, "GdiSurfaceCreate") : NULL;
        pgl_sf_flip = g ? (pgl_sf_flip_fn)(void *)GetProcAddress(g, "GdiSurfaceFlip") : NULL;
        pgl_sf_free = g ? (pgl_sf_free_fn)(void *)GetProcAddress(g, "GdiSurfaceFree") : NULL;
        pgl_sf_state = pgl_sf_create && pgl_sf_flip && pgl_sf_free && !(off && off[0] == '0') ? 1 : -1;
    }
    return pgl_sf_state > 0 && drv->image_wrap != NULL;
}

PGL_UNUSED static void winchain_destroy(pgl_driver *drv, pgl_winchain *c)
{
    for (int i = 0; i < 2; i++) {
        if (c->img[i]) drv->image_destroy(drv, c->img[i]);      /* flushes: nothing renders into the memory any more */
        if (c->mem[i] && pgl_sf_free) pgl_sf_free(c->mem[i]);
        c->img[i] = NULL; c->mem[i] = NULL;
    }
    c->shared = 0; c->w = c->h = 0;
}

/* (re)create the buffers for a w x h client area; 0: out of memory (the chain is empty) */
PGL_UNUSED static int winchain_create(pgl_driver *drv, pgl_winchain *c, HWND hwnd, int w, int h)
{
    winchain_destroy(drv, c);
    c->hwnd = hwnd; c->back = 0;
    if (hwnd && winchain_can_share(drv)) {
        c->mem[0] = pgl_sf_create(hwnd, 0, w, h);
        c->mem[1] = c->mem[0] ? pgl_sf_create(hwnd, 1, w, h) : NULL;
        if (c->mem[1]) {
            c->img[0] = drv->image_wrap(drv, w, h, PGL_FMT_BGRA8, c->mem[0]);
            c->img[1] = drv->image_wrap(drv, w, h, PGL_FMT_BGRA8, c->mem[1]);
        }
        if (c->img[0] && c->img[1]) { c->shared = 1; c->w = w; c->h = h; return 1; }
        winchain_destroy(drv, c);
        c->hwnd = hwnd;
    }
    c->img[0] = drv->image_create(drv, w, h, PGL_FMT_BGRA8);
    if (!c->img[0]) return 0;
    c->w = w; c->h = h;
    return 1;
}

static inline drv_image *winchain_back(const pgl_winchain *c) { return c->img[c->shared ? c->back : 0]; }

/* Show the back buffer in the window's client area (dst NULL: at 0,0 unscaled; src NULL: all of it). bottom_up: row 0
 * of the image is the bottom line (OpenGL). copy: the back buffer must keep its contents (D3DSWAPEFFECT_COPY,
 * DXGI_SWAP_EFFECT_DISCARD's "sequential" cousins, GL front-buffer rendering). Returns 1 when the buffers were
 * exchanged: winchain_back() is another image now and the caller binds it. */
PGL_UNUSED static int winchain_present(pgl_driver *drv, pgl_winchain *c, HDC hdc, HWND target, const RECT *src, const RECT *dst, int bottom_up, int copy)
{
    drv_image *b = winchain_back(c);
    if (!b) return 0;
    drv->flush(drv);
    HWND hwnd = target ? target : c->hwnd;
    int plain = !src && !dst && hwnd == c->hwnd;
    if (c->shared && plain) {
        int r = pgl_sf_flip(c->hwnd, c->back, (bottom_up ? 1u : 0u) | (copy ? 2u : 0u));
        if (r == 1) { c->flips++; c->back ^= 1; return 1; }
        if (r == 2) { c->copies++; return 0; }
    }
    /* the copy: SetDIBitsToDevice / StretchDIBits */
    u32 *px = drv->image_map ? drv->image_map(drv, b) : NULL, *tmp = NULL;
    if (!px) {
        tmp = malloc((size_t)c->w * (size_t)c->h * 4);
        if (!tmp) return 0;
        drv->image_read(drv, b, 0, 0, c->w, c->h, tmp, c->w);
        px = tmp;
    }
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = c->w; bi.bmiHeader.biHeight = bottom_up ? c->h : -c->h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = hdc ? hdc : (hwnd ? GetDC(hwnd) : NULL);
    if (dc) {
        RECT s = { 0, 0, c->w, c->h }, d = { 0, 0, c->w, c->h };
        if (src) s = *src;
        if (dst) d = *dst; else if (src) { d.right = s.right - s.left; d.bottom = s.bottom - s.top; }
        int sw = s.right - s.left, sh = s.bottom - s.top, dw = d.right - d.left, dh = d.bottom - d.top;
        /* a DIB's y origin is its bottom-left corner when it is bottom-up */
        int sy = bottom_up ? c->h - s.bottom : s.top;
        if (sw == dw && sh == dh) SetDIBitsToDevice(dc, d.left, d.top, (DWORD)dw, (DWORD)dh, s.left, sy, 0, (UINT)c->h, px, &bi, DIB_RGB_COLORS);
        else if (dw > 0 && dh > 0 && sw > 0 && sh > 0) StretchDIBits(dc, d.left, d.top, dw, dh, s.left, sy, sw, sh, px, &bi, DIB_RGB_COLORS, SRCCOPY);
        if (!hdc) ReleaseDC(hwnd, dc);
    }
    free(tmp);
    c->copies++;
    return 0;
}

#endif
