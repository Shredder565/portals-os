/*
 * d3d9_res.c - the objects of d3d9.dll other than the device: surfaces,
 * textures (2D and cube), vertex and index buffers, vertex declarations,
 * shaders, queries, swap chains (presenting to a window).
 *
 * Every object starts with { vtable, reference count, device } (d3d9_obj),
 * so the IUnknown / GetDevice / private data methods are shared: the
 * vtables point at functions that take the object as `void *`.
 */
#include "d3d9_priv.h"
#include <stdarg.h>

typedef struct { void *vtbl; LONG ref; d3d9_device *dev; } d3d9_obj;
#define M(fn) ((void *)(fn))

void d3d9_trace(const char *fmt, ...)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("D3D9_TRACE"); on = e && e[0] == '1'; }
    if (!on) return;
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    pgl_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    OutputDebugStringA(b);
}

/* ---- shared methods ---- */
static ULONG WINAPI obj_AddRef(void *o) { return (ULONG)InterlockedIncrement(&((d3d9_obj *)o)->ref); }
static HRESULT WINAPI obj_GetDevice(void *o, IDirect3DDevice9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    d3d9_device *d = ((d3d9_obj *)o)->dev;
    IDirect3DDevice9Ex_AddRef(&d->iface);
    *out = (IDirect3DDevice9 *)&d->iface;
    return D3D_OK;
}
static HRESULT WINAPI obj_SetPrivateData(void *o, REFGUID g, const void *d, DWORD n, DWORD f) { (void)o; (void)g; (void)d; (void)n; (void)f; return D3D_OK; }
static HRESULT WINAPI obj_GetPrivateData(void *o, REFGUID g, void *d, DWORD *n) { (void)o; (void)g; (void)d; (void)n; return D3DERR_NOTFOUND; }
static HRESULT WINAPI obj_FreePrivateData(void *o, REFGUID g) { (void)o; (void)g; return D3D_OK; }
static DWORD WINAPI obj_SetPriority(void *o, DWORD p) { (void)o; (void)p; return 0; }
static DWORD WINAPI obj_GetPriority(void *o) { (void)o; return 0; }
static void WINAPI obj_PreLoad(void *o) { (void)o; }
static int qi_is(REFIID iid, const GUID *a, const GUID *b, const GUID *c)
{
    return IsEqualGUID(iid, &IID_IUnknown) || (a && IsEqualGUID(iid, a)) || (b && IsEqualGUID(iid, b)) || (c && IsEqualGUID(iid, c));
}
#define DEV_RELEASE(d) IDirect3DDevice9Ex_Release(&(d)->iface)
#define DEV_ADDREF(d) IDirect3DDevice9Ex_AddRef(&(d)->iface)

/* ==== surfaces =========================================================== */
static HRESULT WINAPI surf_QueryInterface(IDirect3DSurface9 *i, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (qi_is(iid, &IID_IDirect3DSurface9, &IID_IDirect3DResource9, NULL)) { IDirect3DSurface9_AddRef(i); *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI surf_AddRef(IDirect3DSurface9 *i)
{
    d3d9_surface *s = surf_from(i);
    if (s->container) return IUnknown_AddRef(s->container);
    return (ULONG)InterlockedIncrement(&s->ref);
}
void d3d9_surface_destroy(d3d9_surface *s)
{
    if (!s) return;
    if (s->img && !s->img_borrowed) s->dev->drv->image_destroy(s->dev->drv, s->img);
    free(s->lock_mem);
    free(s);
}
static ULONG WINAPI surf_Release(IDirect3DSurface9 *i)
{
    d3d9_surface *s = surf_from(i);
    if (s->container) return IUnknown_Release(s->container);
    LONG r = InterlockedDecrement(&s->ref);
    if (!r) { d3d9_device *d = s->dev; d3d9_surface_destroy(s); DEV_RELEASE(d); }
    return (ULONG)r;
}
static D3DRESOURCETYPE WINAPI surf_GetType(IDirect3DSurface9 *i) { (void)i; return D3DRTYPE_SURFACE; }
static HRESULT WINAPI surf_GetContainer(IDirect3DSurface9 *i, REFIID iid, void **out)
{
    d3d9_surface *s = surf_from(i);
    if (!out) return D3DERR_INVALIDCALL;
    if (s->container) return IUnknown_QueryInterface(s->container, iid, out);
    return IDirect3DDevice9Ex_QueryInterface(&s->dev->iface, iid, out);
}
static HRESULT WINAPI surf_GetDesc(IDirect3DSurface9 *i, D3DSURFACE_DESC *d)
{
    d3d9_surface *s = surf_from(i);
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = s->fmt; d->Type = D3DRTYPE_SURFACE; d->Usage = s->usage; d->Pool = s->pool;
    d->MultiSampleType = s->ms; d->MultiSampleQuality = 0; d->Width = s->w; d->Height = s->h;
    return D3D_OK;
}
/* the surface's pixels in its own format, current */
static int surf_sync_mem(d3d9_surface *s, int discard)
{
    UINT pitch = d3d9_pitch(s->fi, s->w), rows = d3d9_rows(s->fi, s->h);
    int fresh = 0;
    if (!s->lock_mem) { s->lock_mem = calloc(1, (size_t)pitch * rows + 16); s->lock_pitch = pitch; fresh = 1; if (!s->lock_mem) return 0; }
    if ((fresh || s->locked == -1) && !discard && !s->fi->depth && !s->fi->block) {
        u32 *tmp = malloc((size_t)s->w * s->h * 4);
        if (tmp) {
            s->dev->drv->image_read(s->dev->drv, s->img, 0, 0, (int)s->w, (int)s->h, tmp, (int)s->w);
            d3d9_from_bgra(s->fi, tmp, s->lock_mem, pitch, s->w, s->h);
            free(tmp);
        }
    }
    return 1;
}
static HRESULT WINAPI surf_LockRect(IDirect3DSurface9 *i, D3DLOCKED_RECT *lr, const RECT *rect, DWORD flags)
{
    d3d9_surface *s = surf_from(i);
    if (!lr) return D3DERR_INVALIDCALL;
    if (s->locked > 0) return D3DERR_INVALIDCALL;
    if (s->fi->depth && s->fmt != D3DFMT_D16_LOCKABLE) return D3DERR_INVALIDCALL;
    RECT r = { 0, 0, (LONG)s->w, (LONG)s->h };
    if (rect) {
        r = *rect;
        if (r.left < 0 || r.top < 0 || r.right > (LONG)s->w || r.bottom > (LONG)s->h || r.left >= r.right || r.top >= r.bottom) return D3DERR_INVALIDCALL;
    }
    EnterCriticalSection(&s->dev->lock);
    int ok = surf_sync_mem(s, (flags & D3DLOCK_DISCARD) && !rect);
    LeaveCriticalSection(&s->dev->lock);
    if (!ok) return E_OUTOFMEMORY;
    s->locked = 1; s->lock_readonly = (flags & D3DLOCK_READONLY) != 0; s->lock_rect = r;
    lr->Pitch = (INT)s->lock_pitch;
    if (s->fi->block) lr->pBits = s->lock_mem + (size_t)(r.top / 4) * s->lock_pitch + (size_t)(r.left / 4) * s->fi->bpp;
    else lr->pBits = s->lock_mem + (size_t)r.top * s->lock_pitch + (size_t)r.left * s->fi->bpp;
    return D3D_OK;
}
/* lock_mem -> the driver image (the locked rectangle; block formats whole) */
static void surf_upload(d3d9_surface *s, const RECT *r)
{
    if (s->fi->depth) return;
    RECT a = { 0, 0, (LONG)s->w, (LONG)s->h };
    if (r && !s->fi->block) a = *r;
    UINT w = (UINT)(a.right - a.left), h = (UINT)(a.bottom - a.top);
    u32 *tmp = malloc((size_t)w * h * 4 + 16);
    if (!tmp) return;
    const u8 *src = s->fi->block ? s->lock_mem : s->lock_mem + (size_t)a.top * s->lock_pitch + (size_t)a.left * s->fi->bpp;
    d3d9_to_bgra(s->fi, src, s->lock_pitch, tmp, w, h);
    s->dev->drv->image_write(s->dev->drv, s->img, a.left, a.top, (int)w, (int)h, tmp, (int)w);
    free(tmp);
}
static HRESULT WINAPI surf_UnlockRect(IDirect3DSurface9 *i)
{
    d3d9_surface *s = surf_from(i);
    if (s->locked <= 0) return D3DERR_INVALIDCALL;
    EnterCriticalSection(&s->dev->lock);
    if (!s->lock_readonly) {
        surf_upload(s, &s->lock_rect);
        if (s->tex && s->level == 0 && (s->tex->usage & D3DUSAGE_AUTOGENMIPMAP)) d3d9_texture_genmips(s->tex);
    }
    s->locked = 0;
    LeaveCriticalSection(&s->dev->lock);
    return D3D_OK;
}
static HRESULT WINAPI surf_GetDC(IDirect3DSurface9 *i, HDC *dc) { (void)i; if (dc) *dc = NULL; return D3DERR_INVALIDCALL; }
static HRESULT WINAPI surf_ReleaseDC(IDirect3DSurface9 *i, HDC dc) { (void)i; (void)dc; return D3DERR_INVALIDCALL; }
static const IDirect3DSurface9Vtbl surface_vtbl = {
    surf_QueryInterface, surf_AddRef, surf_Release, M(obj_GetDevice), M(obj_SetPrivateData), M(obj_GetPrivateData), M(obj_FreePrivateData),
    M(obj_SetPriority), M(obj_GetPriority), M(obj_PreLoad), surf_GetType, surf_GetContainer, surf_GetDesc, surf_LockRect, surf_UnlockRect, surf_GetDC, surf_ReleaseDC,
};

HRESULT d3d9_surface_create(d3d9_device *dev, UINT w, UINT h, D3DFORMAT fmt, DWORD usage, D3DPOOL pool, IUnknown *container, d3d9_surface **out)
{
    const d3d9_fmt_info *fi = d3d9_format(fmt);
    *out = NULL;
    if (!fi || !w || !h || w > PGL_MAX_TEX_SIZE || h > PGL_MAX_TEX_SIZE) return D3DERR_INVALIDCALL;
    d3d9_surface *s = pgl_zalloc(sizeof *s);
    s->iface.lpVtbl = (IDirect3DSurface9Vtbl *)&surface_vtbl;
    s->ref = 1; s->dev = dev; s->container = container;
    s->w = w; s->h = h; s->fmt = fmt; s->fi = fi; s->usage = usage; s->pool = pool;
    s->img = dev->drv->image_create(dev->drv, (int)w, (int)h, fi->depth ? PGL_FMT_D24S8 : PGL_FMT_BGRA8);
    if (!s->img) { free(s); return D3DERR_OUTOFVIDEOMEMORY; }
    if (!fi->depth && !fi->alpha) d3d9_surface_fill(s, NULL, 0xFF000000u);
    if (!container) DEV_ADDREF(dev);
    *out = s;
    return D3D_OK;
}
/* the image was written by rendering or a copy: the copy in the surface's own format is stale */
void d3d9_surface_touched(d3d9_surface *s) { if (s->lock_mem && s->locked == 0) s->locked = -1; }
#define surf_touched d3d9_surface_touched

void d3d9_surface_fill(d3d9_surface *s, const RECT *r, u32 bgra)
{
    RECT a = { 0, 0, (LONG)s->w, (LONG)s->h };
    if (r) { a = *r; if (a.left < 0) a.left = 0; if (a.top < 0) a.top = 0; if (a.right > (LONG)s->w) a.right = (LONG)s->w; if (a.bottom > (LONG)s->h) a.bottom = (LONG)s->h; }
    int w = a.right - a.left, h = a.bottom - a.top;
    if (w <= 0 || h <= 0) return;
    u32 *row = malloc((size_t)w * 4);
    if (!row) return;
    for (int x = 0; x < w; x++) row[x] = bgra;
    for (int y = 0; y < h; y++) s->dev->drv->image_write(s->dev->drv, s->img, a.left, a.top + y, w, 1, row, w);
    free(row);
    surf_touched(s);
}
HRESULT d3d9_surface_copy(d3d9_surface *src, const RECT *sr, d3d9_surface *dst, const RECT *dr, int linear)
{
    RECT a = { 0, 0, (LONG)src->w, (LONG)src->h }, b = { 0, 0, (LONG)dst->w, (LONG)dst->h };
    if (sr) a = *sr;
    if (dr) b = *dr;
    if (a.left < 0 || a.top < 0 || a.right > (LONG)src->w || a.bottom > (LONG)src->h || a.left >= a.right || a.top >= a.bottom) return D3DERR_INVALIDCALL;
    if (b.left < 0 || b.top < 0 || b.right > (LONG)dst->w || b.bottom > (LONG)dst->h || b.left >= b.right || b.top >= b.bottom) return D3DERR_INVALIDCALL;
    if (src->fi->depth != dst->fi->depth) return D3DERR_INVALIDCALL;
    pgl_driver *drv = src->dev->drv;
    int sw = a.right - a.left, sh = a.bottom - a.top, dw = b.right - b.left, dh = b.bottom - b.top;
    u32 *sp = malloc((size_t)sw * sh * 4), *dp = malloc((size_t)dw * dh * 4);
    if (!sp || !dp) { free(sp); free(dp); return E_OUTOFMEMORY; }
    drv->image_read(drv, src->img, a.left, a.top, sw, sh, sp, sw);
    RECT s0 = { 0, 0, sw, sh }, d0 = { 0, 0, dw, dh };
    d3d9_stretch(sp, sw, sh, &s0, dp, dw, dh, &d0, linear && !src->fi->depth);
    if (!src->fi->depth && !dst->fi->alpha) for (int k = 0; k < dw * dh; k++) dp[k] |= 0xFF000000u;
    drv->image_write(drv, dst->img, b.left, b.top, dw, dh, dp, dw);
    free(sp); free(dp);
    surf_touched(dst);
    if (dst->tex && dst->level == 0 && (dst->tex->usage & D3DUSAGE_AUTOGENMIPMAP)) d3d9_texture_genmips(dst->tex);
    return D3D_OK;
}

/* ==== textures =========================================================== */
static HRESULT WINAPI tex_QueryInterface(IDirect3DBaseTexture9 *i, REFIID iid, void **out)
{
    d3d9_texture *t = tex_from(i);
    if (!out) return E_POINTER;
    if (qi_is(iid, &IID_IDirect3DBaseTexture9, &IID_IDirect3DResource9, t->is_cube ? &IID_IDirect3DCubeTexture9 : &IID_IDirect3DTexture9)) { obj_AddRef(t); *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI tex_Release(IDirect3DBaseTexture9 *i)
{
    d3d9_texture *t = tex_from(i);
    LONG r = InterlockedDecrement(&t->ref);
    if (!r) {
        d3d9_device *d = t->dev;
        EnterCriticalSection(&d->lock);
        d->drv->texture_destroy(d->drv, t->drv);
        for (int f = 0; f < 6; f++) for (UINT l = 0; l < t->levels; l++) d3d9_surface_destroy(t->surf[f][l]);
        LeaveCriticalSection(&d->lock);
        free(t);
        DEV_RELEASE(d);
    }
    return (ULONG)r;
}
static D3DRESOURCETYPE WINAPI tex_GetType(IDirect3DBaseTexture9 *i) { return tex_from(i)->is_cube ? D3DRTYPE_CUBETEXTURE : D3DRTYPE_TEXTURE; }
static DWORD WINAPI tex_SetLOD(IDirect3DBaseTexture9 *i, DWORD lod) { d3d9_texture *t = tex_from(i); DWORD old = t->lod; t->lod = lod < t->levels ? lod : t->levels - 1; return old; }
static DWORD WINAPI tex_GetLOD(IDirect3DBaseTexture9 *i) { return tex_from(i)->lod; }
static DWORD WINAPI tex_GetLevelCount(IDirect3DBaseTexture9 *i) { d3d9_texture *t = tex_from(i); return (t->usage & D3DUSAGE_AUTOGENMIPMAP) ? 1 : t->levels; }
static HRESULT WINAPI tex_SetAutoGenFilterType(IDirect3DBaseTexture9 *i, D3DTEXTUREFILTERTYPE f) { tex_from(i)->autogen_filter = f; return D3D_OK; }
static D3DTEXTUREFILTERTYPE WINAPI tex_GetAutoGenFilterType(IDirect3DBaseTexture9 *i) { return tex_from(i)->autogen_filter; }
void d3d9_texture_genmips(d3d9_texture *t)
{
    pgl_driver *drv = t->dev->drv;
    for (int f = 0; f < (t->is_cube ? 6 : 1); f++)
        for (UINT l = 1; l < t->levels; l++) {
            d3d9_surface *a = t->surf[f][l - 1], *b = t->surf[f][l];
            u32 *sp = malloc((size_t)a->w * a->h * 4), *dp = malloc((size_t)b->w * b->h * 4);
            if (sp && dp) {
                drv->image_read(drv, a->img, 0, 0, (int)a->w, (int)a->h, sp, (int)a->w);
                for (UINT y = 0; y < b->h; y++) for (UINT x = 0; x < b->w; x++) {
                    UINT x0 = x * 2 < a->w ? x * 2 : a->w - 1, x1 = x * 2 + 1 < a->w ? x * 2 + 1 : a->w - 1, y0 = y * 2 < a->h ? y * 2 : a->h - 1, y1 = y * 2 + 1 < a->h ? y * 2 + 1 : a->h - 1;
                    u32 p[4] = { sp[y0 * a->w + x0], sp[y0 * a->w + x1], sp[y1 * a->w + x0], sp[y1 * a->w + x1] }, o = 0;
                    for (int s = 0; s < 32; s += 8) o |= ((((p[0] >> s) & 255) + ((p[1] >> s) & 255) + ((p[2] >> s) & 255) + ((p[3] >> s) & 255) + 2) / 4) << s;
                    dp[y * b->w + x] = o;
                }
                drv->image_write(drv, b->img, 0, 0, (int)b->w, (int)b->h, dp, (int)b->w);
                surf_touched(b);
            }
            free(sp); free(dp);
        }
}
static void WINAPI tex_GenerateMipSubLevels(IDirect3DBaseTexture9 *i) { d3d9_texture *t = tex_from(i); EnterCriticalSection(&t->dev->lock); d3d9_texture_genmips(t); LeaveCriticalSection(&t->dev->lock); }
static d3d9_surface *tex_level(d3d9_texture *t, UINT face, UINT level)
{
    if (face >= (t->is_cube ? 6u : 1u) || level >= t->levels) return NULL;
    if ((t->usage & D3DUSAGE_AUTOGENMIPMAP) && level) return NULL;
    return t->surf[face][level];
}
static HRESULT WINAPI tex2d_GetLevelDesc(IDirect3DTexture9 *i, UINT level, D3DSURFACE_DESC *d) { d3d9_surface *s = tex_level((d3d9_texture *)i, 0, level); return s ? surf_GetDesc(&s->iface, d) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI tex2d_GetSurfaceLevel(IDirect3DTexture9 *i, UINT level, IDirect3DSurface9 **out)
{
    d3d9_surface *s = tex_level((d3d9_texture *)i, 0, level);
    if (!out) return D3DERR_INVALIDCALL;
    if (!s) { *out = NULL; return D3DERR_INVALIDCALL; }
    surf_AddRef(&s->iface);
    *out = &s->iface;
    return D3D_OK;
}
static HRESULT WINAPI tex2d_LockRect(IDirect3DTexture9 *i, UINT level, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) { d3d9_surface *s = tex_level((d3d9_texture *)i, 0, level); return s ? surf_LockRect(&s->iface, lr, r, flags) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI tex2d_UnlockRect(IDirect3DTexture9 *i, UINT level) { d3d9_surface *s = tex_level((d3d9_texture *)i, 0, level); return s ? surf_UnlockRect(&s->iface) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI tex2d_AddDirtyRect(IDirect3DTexture9 *i, const RECT *r) { (void)i; (void)r; return D3D_OK; }
static const IDirect3DTexture9Vtbl texture_vtbl = {
    M(tex_QueryInterface), M(obj_AddRef), M(tex_Release), M(obj_GetDevice), M(obj_SetPrivateData), M(obj_GetPrivateData), M(obj_FreePrivateData),
    M(obj_SetPriority), M(obj_GetPriority), M(obj_PreLoad), M(tex_GetType), M(tex_SetLOD), M(tex_GetLOD), M(tex_GetLevelCount), M(tex_SetAutoGenFilterType),
    M(tex_GetAutoGenFilterType), M(tex_GenerateMipSubLevels), tex2d_GetLevelDesc, tex2d_GetSurfaceLevel, tex2d_LockRect, tex2d_UnlockRect, tex2d_AddDirtyRect,
};
static HRESULT WINAPI cube_GetLevelDesc(IDirect3DCubeTexture9 *i, UINT level, D3DSURFACE_DESC *d) { d3d9_surface *s = tex_level((d3d9_texture *)i, 0, level); return s ? surf_GetDesc(&s->iface, d) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI cube_GetCubeMapSurface(IDirect3DCubeTexture9 *i, D3DCUBEMAP_FACES f, UINT level, IDirect3DSurface9 **out)
{
    d3d9_surface *s = tex_level((d3d9_texture *)i, (UINT)f, level);
    if (!out) return D3DERR_INVALIDCALL;
    if (!s) { *out = NULL; return D3DERR_INVALIDCALL; }
    surf_AddRef(&s->iface);
    *out = &s->iface;
    return D3D_OK;
}
static HRESULT WINAPI cube_LockRect(IDirect3DCubeTexture9 *i, D3DCUBEMAP_FACES f, UINT level, D3DLOCKED_RECT *lr, const RECT *r, DWORD flags) { d3d9_surface *s = tex_level((d3d9_texture *)i, (UINT)f, level); return s ? surf_LockRect(&s->iface, lr, r, flags) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI cube_UnlockRect(IDirect3DCubeTexture9 *i, D3DCUBEMAP_FACES f, UINT level) { d3d9_surface *s = tex_level((d3d9_texture *)i, (UINT)f, level); return s ? surf_UnlockRect(&s->iface) : D3DERR_INVALIDCALL; }
static HRESULT WINAPI cube_AddDirtyRect(IDirect3DCubeTexture9 *i, D3DCUBEMAP_FACES f, const RECT *r) { (void)i; (void)f; (void)r; return D3D_OK; }
static const IDirect3DCubeTexture9Vtbl cube_vtbl = {
    M(tex_QueryInterface), M(obj_AddRef), M(tex_Release), M(obj_GetDevice), M(obj_SetPrivateData), M(obj_GetPrivateData), M(obj_FreePrivateData),
    M(obj_SetPriority), M(obj_GetPriority), M(obj_PreLoad), M(tex_GetType), M(tex_SetLOD), M(tex_GetLOD), M(tex_GetLevelCount), M(tex_SetAutoGenFilterType),
    M(tex_GetAutoGenFilterType), M(tex_GenerateMipSubLevels), cube_GetLevelDesc, cube_GetCubeMapSurface, cube_LockRect, cube_UnlockRect, cube_AddDirtyRect,
};

HRESULT d3d9_texture_create(d3d9_device *dev, int cube, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, d3d9_texture **out)
{
    *out = NULL;
    const d3d9_fmt_info *fi = d3d9_format(fmt);
    if (!fi || !w || !h || w > PGL_MAX_TEX_SIZE || h > PGL_MAX_TEX_SIZE) return D3DERR_INVALIDCALL;
    UINT full = 1;
    for (UINT m = w > h ? w : h; m > 1; m >>= 1) full++;
    if (levels == 0 || levels > full) levels = full;
    if ((usage & D3DUSAGE_AUTOGENMIPMAP)) levels = full;
    if (levels > PGL_MAX_LEVELS) levels = PGL_MAX_LEVELS;
    d3d9_texture *t = pgl_zalloc(sizeof *t);
    t->iface.tex.lpVtbl = cube ? (IDirect3DTexture9Vtbl *)&cube_vtbl : (IDirect3DTexture9Vtbl *)&texture_vtbl;
    t->ref = 1; t->dev = dev; t->is_cube = cube; t->w = w; t->h = h; t->levels = levels; t->fmt = fmt; t->usage = usage; t->pool = pool;
    t->autogen_filter = D3DTEXF_LINEAR;
    t->drv = dev->drv->texture_create(dev->drv, cube ? PGL_TEX_CUBE : PGL_TEX_2D);
    for (int f = 0; f < (cube ? 6 : 1); f++)
        for (UINT l = 0; l < levels; l++) {
            UINT lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            HRESULT hr = d3d9_surface_create(dev, lw, lh, fmt, usage & ~D3DUSAGE_AUTOGENMIPMAP, pool, (IUnknown *)&t->iface, &t->surf[f][l]);
            if (FAILED(hr)) {
                for (int ff = 0; ff < 6; ff++) for (UINT ll = 0; ll < levels; ll++) d3d9_surface_destroy(t->surf[ff][ll]);
                dev->drv->texture_destroy(dev->drv, t->drv);
                free(t);
                return hr;
            }
            t->surf[f][l]->tex = t; t->surf[f][l]->level = (int)l;
            dev->drv->texture_set_image(dev->drv, t->drv, f, (int)l, t->surf[f][l]->img);
        }
    DEV_ADDREF(dev);
    *out = t;
    return D3D_OK;
}

/* ==== vertex and index buffers =========================================== */
static HRESULT WINAPI buf_QueryInterface(void *o, REFIID iid, void **out)
{
    d3d9_buffer *b = o;
    if (!out) return E_POINTER;
    if (qi_is(iid, b->is_index ? &IID_IDirect3DIndexBuffer9 : &IID_IDirect3DVertexBuffer9, &IID_IDirect3DResource9, NULL)) { obj_AddRef(b); *out = b; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI buf_Release(void *o)
{
    d3d9_buffer *b = o;
    LONG r = InterlockedDecrement(&b->ref);
    if (!r) { d3d9_device *d = b->dev; free(b->data); free(b); DEV_RELEASE(d); }
    return (ULONG)r;
}
static D3DRESOURCETYPE WINAPI buf_GetType(void *o) { return ((d3d9_buffer *)o)->is_index ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER; }
static HRESULT WINAPI buf_Lock(void *o, UINT off, UINT size, void **data, DWORD flags)
{
    d3d9_buffer *b = o;
    (void)size; (void)flags;
    if (!data) return D3DERR_INVALIDCALL;
    if (off > b->size) { *data = NULL; return D3DERR_INVALIDCALL; }
    *data = b->data + off;
    return D3D_OK;
}
static HRESULT WINAPI buf_Unlock(void *o) { (void)o; return D3D_OK; }
static HRESULT WINAPI vb_GetDesc(void *o, D3DVERTEXBUFFER_DESC *d)
{
    d3d9_buffer *b = o;
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = D3DFMT_VERTEXDATA; d->Type = D3DRTYPE_VERTEXBUFFER; d->Usage = b->usage; d->Pool = b->pool; d->Size = b->size; d->FVF = b->fvf;
    return D3D_OK;
}
static HRESULT WINAPI ib_GetDesc(void *o, D3DINDEXBUFFER_DESC *d)
{
    d3d9_buffer *b = o;
    if (!d) return D3DERR_INVALIDCALL;
    d->Format = b->fmt; d->Type = D3DRTYPE_INDEXBUFFER; d->Usage = b->usage; d->Pool = b->pool; d->Size = b->size;
    return D3D_OK;
}
static const IDirect3DVertexBuffer9Vtbl vb_vtbl = {
    M(buf_QueryInterface), M(obj_AddRef), M(buf_Release), M(obj_GetDevice), M(obj_SetPrivateData), M(obj_GetPrivateData), M(obj_FreePrivateData),
    M(obj_SetPriority), M(obj_GetPriority), M(obj_PreLoad), M(buf_GetType), M(buf_Lock), M(buf_Unlock), M(vb_GetDesc),
};
static const IDirect3DIndexBuffer9Vtbl ib_vtbl = {
    M(buf_QueryInterface), M(obj_AddRef), M(buf_Release), M(obj_GetDevice), M(obj_SetPrivateData), M(obj_GetPrivateData), M(obj_FreePrivateData),
    M(obj_SetPriority), M(obj_GetPriority), M(obj_PreLoad), M(buf_GetType), M(buf_Lock), M(buf_Unlock), M(ib_GetDesc),
};
HRESULT d3d9_buffer_create(d3d9_device *dev, int index, UINT size, DWORD usage, DWORD fvf, D3DFORMAT fmt, D3DPOOL pool, d3d9_buffer **out)
{
    *out = NULL;
    if (!size || size > (256u << 20)) return D3DERR_INVALIDCALL;
    if (index && fmt != D3DFMT_INDEX16 && fmt != D3DFMT_INDEX32) return D3DERR_INVALIDCALL;
    d3d9_buffer *b = pgl_zalloc(sizeof *b);
    b->iface.vb.lpVtbl = index ? (IDirect3DVertexBuffer9Vtbl *)&ib_vtbl : (IDirect3DVertexBuffer9Vtbl *)&vb_vtbl;
    b->ref = 1; b->dev = dev; b->is_index = index; b->size = size; b->usage = usage; b->fvf = fvf; b->fmt = fmt; b->pool = pool;
    b->data = calloc(1, (size_t)size + 16);
    if (!b->data) { free(b); return D3DERR_OUTOFVIDEOMEMORY; }
    DEV_ADDREF(dev);
    *out = b;
    return D3D_OK;
}

/* ==== vertex declarations ================================================ */
static HRESULT WINAPI decl_QueryInterface(void *o, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (qi_is(iid, &IID_IDirect3DVertexDeclaration9, NULL, NULL)) { obj_AddRef(o); *out = o; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI decl_Release(void *o)
{
    d3d9_vdecl *v = o;
    LONG r = InterlockedDecrement(&v->ref);
    if (!r) { d3d9_device *d = v->dev; free(v); DEV_RELEASE(d); }
    return (ULONG)r;
}
static HRESULT WINAPI decl_GetDeclaration(void *o, D3DVERTEXELEMENT9 *el, UINT *n)
{
    d3d9_vdecl *v = o;
    static const D3DVERTEXELEMENT9 end = D3DDECL_END();
    if (!n) return D3DERR_INVALIDCALL;
    *n = v->nel + 1;
    if (el) { memcpy(el, v->el, sizeof *el * v->nel); el[v->nel] = end; }
    return D3D_OK;
}
static const IDirect3DVertexDeclaration9Vtbl decl_vtbl = { M(decl_QueryInterface), M(obj_AddRef), M(decl_Release), M(obj_GetDevice), M(decl_GetDeclaration) };
HRESULT d3d9_vdecl_create(d3d9_device *dev, const D3DVERTEXELEMENT9 *el, DWORD fvf, d3d9_vdecl **out)
{
    *out = NULL;
    d3d9_vdecl *v = pgl_zalloc(sizeof *v);
    v->iface.lpVtbl = (IDirect3DVertexDeclaration9Vtbl *)&decl_vtbl;
    v->ref = 1; v->dev = dev; v->fvf = fvf;
    if (el) {
        while (v->nel < 64 && el[v->nel].Stream != 0xFF) {
            if (el[v->nel].Stream >= D3D9_STREAMS || el[v->nel].Type > D3DDECLTYPE_FLOAT16_4) { free(v); return D3DERR_INVALIDCALL; }
            v->el[v->nel] = el[v->nel]; v->nel++;
        }
    } else d3d9_fvf_to_decl(fvf, v->el, &v->nel);
    DEV_ADDREF(dev);
    *out = v;
    return D3D_OK;
}

/* ==== shaders ============================================================ */
static HRESULT WINAPI sh_QueryInterface(void *o, REFIID iid, void **out)
{
    d3d9_shader *s = o;
    if (!out) return E_POINTER;
    if (qi_is(iid, s->is_ps ? &IID_IDirect3DPixelShader9 : &IID_IDirect3DVertexShader9, NULL, NULL)) { obj_AddRef(o); *out = o; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI sh_Release(void *o)
{
    d3d9_shader *s = o;
    LONG r = InterlockedDecrement(&s->ref);
    if (!r) {
        d3d9_device *d = s->dev;
        EnterCriticalSection(&d->lock);
        d3d9_progs_flush(d, s->id);
        for (int i = 0; i < D3D9_PS_VARIANTS; i++) if (s->var[i].used) { d3d9_progs_flush(d, s->var[i].id); sm3_free(&s->var[i].tr); }
        LeaveCriticalSection(&d->lock);
        sm3_free(&s->tr);
        free(s->code); free(s);
        DEV_RELEASE(d);
    }
    return (ULONG)r;
}
static HRESULT WINAPI sh_GetFunction(void *o, void *data, UINT *size)
{
    d3d9_shader *s = o;
    if (!size) return D3DERR_INVALIDCALL;
    if (!data) { *size = s->ntokens * 4; return D3D_OK; }
    if (*size < s->ntokens * 4) return D3DERR_INVALIDCALL;
    memcpy(data, s->code, (size_t)s->ntokens * 4);
    return D3D_OK;
}
static const IDirect3DVertexShader9Vtbl shader_vtbl = { M(sh_QueryInterface), M(obj_AddRef), M(sh_Release), M(obj_GetDevice), M(sh_GetFunction) };
HRESULT d3d9_shader_create(d3d9_device *dev, int ps, const DWORD *code, d3d9_shader **out)
{
    *out = NULL;
    if (!code) return D3DERR_INVALIDCALL;
    int n = sm3_length((const u32 *)code, 1 << 18);
    if (!n || ((code[0] >> 16) == 0xFFFF) != (ps != 0)) return D3DERR_INVALIDCALL;
    d3d9_shader *s = pgl_zalloc(sizeof *s);
    char err[200];
    if (!sm3_translate((const u32 *)code, n, &d3d9_layout, NULL, &s->tr, err, sizeof err)) {
        /* what the translator does not know (see README: ps_1_x texture address instructions, predicates) */
        d3d9_trace("d3d9: Create%sShader: %s\n", ps ? "Pixel" : "Vertex", err);
        OutputDebugStringA("d3d9: shader not supported: "); OutputDebugStringA(err); OutputDebugStringA("\n");
        free(s);
        return D3DERR_INVALIDCALL;
    }
    s->iface.vs.lpVtbl = (IDirect3DVertexShader9Vtbl *)&shader_vtbl;
    s->ref = 1; s->dev = dev; s->is_ps = ps; s->id = ++dev->shader_ids;
    s->ntokens = (UINT)n;
    s->code = malloc((size_t)n * 4);
    memcpy(s->code, code, (size_t)n * 4);
    DEV_ADDREF(dev);
    *out = s;
    return D3D_OK;
}
/* the translation of a pixel shader with fog appended / cube map stages (ps_1_x) */
const sm3_shader *d3d9_shader_variant(d3d9_shader *s, const sm3_options *opt, int *id)
{
    int need_cube = s->tr.major == 1 ? (int)(opt->cube_mask & s->tr.samp_used) : 0, need_fog = s->tr.major < 3 ? opt->fog : SM3_FOG_NONE;
    if (!need_cube && !need_fog) { *id = s->id; return &s->tr; }
    sm3_options o = { need_fog, (u32)need_cube };
    int slot = -1;
    for (int i = 0; i < D3D9_PS_VARIANTS; i++) {
        if (s->var[i].used && s->var[i].opt.fog == o.fog && s->var[i].opt.cube_mask == o.cube_mask) { *id = s->var[i].id; return &s->var[i].tr; }
        if (!s->var[i].used && slot < 0) slot = i;
    }
    if (slot < 0) { slot = 0; d3d9_progs_flush(s->dev, s->var[0].id); sm3_free(&s->var[0].tr); s->var[0].used = 0; }
    char err[160];
    if (!sm3_translate((const u32 *)s->code, (int)s->ntokens, &d3d9_layout, &o, &s->var[slot].tr, err, sizeof err)) { *id = s->id; return &s->tr; }
    s->var[slot].used = 1; s->var[slot].opt = o; s->var[slot].id = ++s->dev->shader_ids;
    *id = s->var[slot].id;
    return &s->var[slot].tr;
}

/* ==== queries (stubs that answer at once) ================================ */
static HRESULT WINAPI q_QueryInterface(void *o, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (qi_is(iid, &IID_IDirect3DQuery9, NULL, NULL)) { obj_AddRef(o); *out = o; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI q_Release(void *o)
{
    d3d9_query *q = o;
    LONG r = InterlockedDecrement(&q->ref);
    if (!r) { d3d9_device *d = q->dev; free(q); DEV_RELEASE(d); }
    return (ULONG)r;
}
static D3DQUERYTYPE WINAPI q_GetType(void *o) { return ((d3d9_query *)o)->type; }
static DWORD WINAPI q_GetDataSize(void *o)
{
    switch (((d3d9_query *)o)->type) {
    case D3DQUERYTYPE_EVENT: return sizeof(BOOL);
    case D3DQUERYTYPE_OCCLUSION: return sizeof(DWORD);
    case D3DQUERYTYPE_TIMESTAMP: return sizeof(UINT64);
    case D3DQUERYTYPE_TIMESTAMPDISJOINT: return sizeof(BOOL);
    case D3DQUERYTYPE_TIMESTAMPFREQ: return sizeof(UINT64);
    default: return 0;
    }
}
static HRESULT WINAPI q_Issue(void *o, DWORD flags)
{
    d3d9_query *q = o;
    if (flags & D3DISSUE_END) { EnterCriticalSection(&q->dev->lock); q->dev->drv->flush(q->dev->drv); LeaveCriticalSection(&q->dev->lock); q->issued = 1; }
    return D3D_OK;
}
static HRESULT WINAPI q_GetData(void *o, void *data, DWORD size, DWORD flags)
{
    d3d9_query *q = o;
    (void)flags;
    if (!data || !size) return S_OK;
    UINT64 v = 0;
    switch (q->type) {
    case D3DQUERYTYPE_EVENT: v = TRUE; break;
    case D3DQUERYTYPE_OCCLUSION: v = 1; break;            /* not counted: every query reports "visible" */
    case D3DQUERYTYPE_TIMESTAMP: v = plat_usec() * 1000u; break;
    case D3DQUERYTYPE_TIMESTAMPDISJOINT: v = FALSE; break;
    case D3DQUERYTYPE_TIMESTAMPFREQ: v = 1000000000u; break;
    default: break;
    }
    memcpy(data, &v, size < q_GetDataSize(o) ? size : q_GetDataSize(o));
    return S_OK;
}
static const IDirect3DQuery9Vtbl query_vtbl = { M(q_QueryInterface), M(obj_AddRef), M(q_Release), M(obj_GetDevice), M(q_GetType), M(q_GetDataSize), M(q_Issue), M(q_GetData) };
HRESULT d3d9_query_create(d3d9_device *dev, D3DQUERYTYPE type, d3d9_query **out)
{
    int ok = type == D3DQUERYTYPE_EVENT || type == D3DQUERYTYPE_OCCLUSION || type == D3DQUERYTYPE_TIMESTAMP || type == D3DQUERYTYPE_TIMESTAMPDISJOINT || type == D3DQUERYTYPE_TIMESTAMPFREQ;
    if (!ok) return D3DERR_NOTAVAILABLE;
    if (!out) return D3D_OK;                      /* a support check */
    d3d9_query *q = pgl_zalloc(sizeof *q);
    q->iface.lpVtbl = (IDirect3DQuery9Vtbl *)&query_vtbl;
    q->ref = 1; q->dev = dev; q->type = type;
    DEV_ADDREF(dev);
    *out = q;
    return D3D_OK;
}

/* ==== swap chains ======================================================== */
static HRESULT WINAPI sc_QueryInterface(IDirect3DSwapChain9Ex *i, REFIID iid, void **out)
{
    d3d9_swapchain *sc = (d3d9_swapchain *)i;
    if (!out) return E_POINTER;
    if (qi_is(iid, &IID_IDirect3DSwapChain9, sc->dev->is_ex ? &IID_IDirect3DSwapChain9Ex : NULL, NULL)) { IDirect3DSwapChain9Ex_AddRef(i); *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
/* the implicit swap chain lives as long as the device: its references are the device's */
static ULONG WINAPI sc_AddRef(IDirect3DSwapChain9Ex *i)
{
    d3d9_swapchain *sc = (d3d9_swapchain *)i;
    if (sc->implicit) return DEV_ADDREF(sc->dev);
    return (ULONG)InterlockedIncrement(&sc->ref);
}
void d3d9_swapchain_destroy(d3d9_swapchain *sc)
{
    if (!sc) return;
    if (sc->borderless && sc->hwnd && IsWindow(sc->hwnd)) {
        SetWindowLongA(sc->hwnd, GWL_STYLE, sc->saved_style);
        SetWindowPos(sc->hwnd, NULL, sc->saved_rect.left, sc->saved_rect.top, sc->saved_rect.right - sc->saved_rect.left, sc->saved_rect.bottom - sc->saved_rect.top, SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    if (sc->mode_changed) ChangeDisplaySettingsA(NULL, 0);
    d3d9_surface_destroy(sc->back);
    winchain_destroy(sc->dev->drv, &sc->chain);
    free(sc);
}
static ULONG WINAPI sc_Release(IDirect3DSwapChain9Ex *i)
{
    d3d9_swapchain *sc = (d3d9_swapchain *)i;
    if (sc->implicit) return DEV_RELEASE(sc->dev);
    LONG r = InterlockedDecrement(&sc->ref);
    if (!r) {
        d3d9_device *d = sc->dev;
        EnterCriticalSection(&d->lock);
        for (int k = 0; k < d->nswap; k++) if (d->swap[k] == sc) { d->swap[k] = d->swap[--d->nswap]; break; }
        for (int k = 0; k < 4; k++) if (d->rt[k] == sc->back) d->rt[k] = k == 0 ? d->swap[0]->back : NULL;
        d->drv->flush(d->drv);
        d3d9_swapchain_destroy(sc);
        LeaveCriticalSection(&d->lock);
        DEV_RELEASE(d);
    }
    return (ULONG)r;
}

HRESULT d3d9_swapchain_present(d3d9_swapchain *sc, const RECT *src, const RECT *dst, HWND override)
{
    d3d9_device *dev = sc->dev;
    pgl_driver *drv = dev->drv;
    HWND hwnd = override ? override : sc->hwnd;
    EnterCriticalSection(&dev->lock);
    d3d9_surface *b = sc->back;
    if (hwnd && IsWindow(hwnd)) {
        /* the back buffer fills the client area (stretched when their sizes differ, as on Windows). When it has the
         * client area's size the frame is flipped to the compositor, not copied (winchain.h) - unless the swap
         * effect promises that the back buffer keeps its contents */
        RECT d;
        GetClientRect(hwnd, &d);
        int same = !src && !dst && d.right == (LONG)b->w && d.bottom == (LONG)b->h;
        if (winchain_present(drv, &sc->chain, NULL, override, src, same ? NULL : (dst ? dst : &d), 0, sc->pp.SwapEffect == D3DSWAPEFFECT_COPY)) {
            b->img = winchain_back(&sc->chain);             /* exchanged: the next frame goes to the other buffer */
            d3d9_surface_touched(b);
        }
    } else drv->flush(drv);
    sc->frames++; dev->frames++;
    UINT interval = sc->pp.PresentationInterval;
    LeaveCriticalSection(&dev->lock);
    /* pace to the compositor's 60 frames a second unless D3DPRESENT_INTERVAL_IMMEDIATE (no real vertical sync yet) */
    u64 now = plat_usec();
    if (interval != D3DPRESENT_INTERVAL_IMMEDIATE && sc->last_present_us && hwnd) {
        u64 n = interval == D3DPRESENT_INTERVAL_TWO ? 2 : interval == D3DPRESENT_INTERVAL_THREE ? 3 : interval == D3DPRESENT_INTERVAL_FOUR ? 4 : 1;
        u64 target = sc->last_present_us + n * 16667u;
        if (now < target && target - now < 200000u) { Sleep((DWORD)((target - now + 999u) / 1000u)); now = plat_usec(); }
    }
    sc->last_present_us = now;
    return D3D_OK;
}
static HRESULT WINAPI sc_Present(IDirect3DSwapChain9Ex *i, const RECT *src, const RECT *dst, HWND override, const RGNDATA *dirty, DWORD flags)
{
    (void)dirty; (void)flags;
    return d3d9_swapchain_present((d3d9_swapchain *)i, src, dst, override);
}
static HRESULT WINAPI sc_GetFrontBufferData(IDirect3DSwapChain9Ex *i, IDirect3DSurface9 *dst)
{
    d3d9_swapchain *sc = (d3d9_swapchain *)i;
    if (!dst) return D3DERR_INVALIDCALL;
    EnterCriticalSection(&sc->dev->lock);
    /* after a flip the frame on the screen is in the chain's other buffer */
    d3d9_surface *b = sc->back;
    drv_image *keep = b->img;
    if (sc->chain.shared && sc->chain.flips) b->img = sc->chain.img[sc->chain.back ^ 1];
    HRESULT hr = d3d9_surface_copy(b, NULL, surf_from(dst), NULL, 0);
    b->img = keep;
    LeaveCriticalSection(&sc->dev->lock);
    return hr;
}
static HRESULT WINAPI sc_GetBackBuffer(IDirect3DSwapChain9Ex *i, UINT idx, D3DBACKBUFFER_TYPE type, IDirect3DSurface9 **out)
{
    d3d9_swapchain *sc = (d3d9_swapchain *)i;
    (void)type;
    if (!out) return D3DERR_INVALIDCALL;
    if (idx != 0) { *out = NULL; return D3DERR_INVALIDCALL; }
    surf_AddRef(&sc->back->iface);
    *out = &sc->back->iface;
    return D3D_OK;
}
static HRESULT WINAPI sc_GetRasterStatus(IDirect3DSwapChain9Ex *i, D3DRASTER_STATUS *rs) { (void)i; if (!rs) return D3DERR_INVALIDCALL; rs->InVBlank = FALSE; rs->ScanLine = 0; return D3D_OK; }
static HRESULT WINAPI sc_GetDisplayMode(IDirect3DSwapChain9Ex *i, D3DDISPLAYMODE *m)
{
    (void)i;
    if (!m) return D3DERR_INVALIDCALL;
    m->Width = (UINT)GetSystemMetrics(SM_CXSCREEN); m->Height = (UINT)GetSystemMetrics(SM_CYSCREEN); m->RefreshRate = 60; m->Format = D3DFMT_X8R8G8B8;
    return D3D_OK;
}
static HRESULT WINAPI sc_GetPresentParameters(IDirect3DSwapChain9Ex *i, D3DPRESENT_PARAMETERS *pp) { if (!pp) return D3DERR_INVALIDCALL; *pp = ((d3d9_swapchain *)i)->pp; return D3D_OK; }
static HRESULT WINAPI sc_GetLastPresentCount(IDirect3DSwapChain9Ex *i, UINT *n) { if (!n) return D3DERR_INVALIDCALL; *n = (UINT)((d3d9_swapchain *)i)->frames; return D3D_OK; }
static HRESULT WINAPI sc_GetPresentStats(IDirect3DSwapChain9Ex *i, D3DPRESENTSTATS *s) { (void)i; if (!s) return D3DERR_INVALIDCALL; memset(s, 0, sizeof *s); return D3D_OK; }
static HRESULT WINAPI sc_GetDisplayModeEx(IDirect3DSwapChain9Ex *i, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *rot)
{
    D3DDISPLAYMODE dm;
    if (!m) return D3DERR_INVALIDCALL;
    sc_GetDisplayMode(i, &dm);
    m->Size = sizeof *m; m->Width = dm.Width; m->Height = dm.Height; m->RefreshRate = dm.RefreshRate; m->Format = dm.Format; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    if (rot) *rot = D3DDISPLAYROTATION_IDENTITY;
    return D3D_OK;
}
static const IDirect3DSwapChain9ExVtbl swapchain_vtbl = {
    sc_QueryInterface, sc_AddRef, sc_Release, sc_Present, sc_GetFrontBufferData, sc_GetBackBuffer, sc_GetRasterStatus, sc_GetDisplayMode, M(obj_GetDevice),
    sc_GetPresentParameters, sc_GetLastPresentCount, sc_GetPresentStats, sc_GetDisplayModeEx,
};

/* size and format of the back buffer; fullscreen is a borderless window covering the screen, in the display mode of the back buffer's size when there is one */
static HRESULT sc_setup(d3d9_swapchain *sc, D3DPRESENT_PARAMETERS *pp)
{
    d3d9_device *dev = sc->dev;
    HWND hwnd = pp->hDeviceWindow ? pp->hDeviceWindow : dev->cp.hFocusWindow;
    if (pp->BackBufferCount > 3) return D3DERR_INVALIDCALL;
    if (!pp->BackBufferCount) pp->BackBufferCount = 1;
    if (pp->BackBufferFormat == D3DFMT_UNKNOWN) pp->BackBufferFormat = D3DFMT_X8R8G8B8;
    const d3d9_fmt_info *fi = d3d9_format(pp->BackBufferFormat);
    if (!fi || fi->depth || fi->block) return D3DERR_INVALIDCALL;
    if (!pp->Windowed && hwnd && IsWindow(hwnd)) {
        if (!sc->borderless) { sc->saved_style = GetWindowLongA(hwnd, GWL_STYLE); GetWindowRect(hwnd, &sc->saved_rect); sc->borderless = 1; }
        SetWindowLongA(hwnd, GWL_STYLE, (LONG)(WS_POPUP | WS_VISIBLE));
        SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        if (!pp->BackBufferWidth) pp->BackBufferWidth = (UINT)GetSystemMetrics(SM_CXSCREEN);
        if (!pp->BackBufferHeight) pp->BackBufferHeight = (UINT)GetSystemMetrics(SM_CYSCREEN);
    } else if (sc->borderless && hwnd && IsWindow(hwnd)) {
        SetWindowLongA(hwnd, GWL_STYLE, sc->saved_style);
        SetWindowPos(hwnd, NULL, sc->saved_rect.left, sc->saved_rect.top, sc->saved_rect.right - sc->saved_rect.left, sc->saved_rect.bottom - sc->saved_rect.top, SWP_NOZORDER | SWP_FRAMECHANGED);
        sc->borderless = 0;
    }
    if (!pp->BackBufferWidth || !pp->BackBufferHeight) {
        RECT rc = { 0, 0, 0, 0 };
        if (hwnd) GetClientRect(hwnd, &rc);
        if (!pp->BackBufferWidth) pp->BackBufferWidth = rc.right > 0 ? (UINT)rc.right : 1;
        if (!pp->BackBufferHeight) pp->BackBufferHeight = rc.bottom > 0 ? (UINT)rc.bottom : 1;
    }
    /* fullscreen: the display mode of the back buffer's size when the display has it (ChangeDisplaySettings; the
     * back buffer is stretched to the screen otherwise), back to the saved mode when the chain becomes windowed or goes */
    if (!pp->Windowed && hwnd && ((int)pp->BackBufferWidth != GetSystemMetrics(SM_CXSCREEN) || (int)pp->BackBufferHeight != GetSystemMetrics(SM_CYSCREEN))) {
        DEVMODEA dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm; dm.dmPelsWidth = pp->BackBufferWidth; dm.dmPelsHeight = pp->BackBufferHeight; dm.dmBitsPerPel = 32;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        if (pp->FullScreen_RefreshRateInHz) { dm.dmDisplayFrequency = pp->FullScreen_RefreshRateInHz; dm.dmFields |= DM_DISPLAYFREQUENCY; }
        if (ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN) == DISP_CHANGE_SUCCESSFUL) {
            sc->mode_changed = 1;
            SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        }
    } else if (pp->Windowed && sc->mode_changed) { ChangeDisplaySettingsA(NULL, 0); sc->mode_changed = 0; }
    d3d9_surface *back;
    HRESULT hr = d3d9_surface_create(dev, pp->BackBufferWidth, pp->BackBufferHeight, pp->BackBufferFormat, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, (IUnknown *)&sc->iface, &back);
    if (FAILED(hr)) return hr;
    dev->drv->flush(dev->drv);
    d3d9_surface_destroy(sc->back);
    /* the back buffer's pixels live in the window chain */
    dev->drv->image_destroy(dev->drv, back->img); back->img = NULL; back->img_borrowed = 1;
    if (!winchain_create(dev->drv, &sc->chain, hwnd && IsWindow(hwnd) ? hwnd : NULL, (int)pp->BackBufferWidth, (int)pp->BackBufferHeight)) { d3d9_surface_destroy(back); sc->back = NULL; return D3DERR_OUTOFVIDEOMEMORY; }
    back->img = winchain_back(&sc->chain);
    if (!back->fi->alpha) d3d9_surface_fill(back, NULL, 0xFF000000u);
    sc->back = back; sc->hwnd = hwnd; sc->pp = *pp;
    return D3D_OK;
}
HRESULT d3d9_swapchain_reset(d3d9_swapchain *sc, D3DPRESENT_PARAMETERS *pp) { return sc_setup(sc, pp); }
HRESULT d3d9_swapchain_create(d3d9_device *dev, D3DPRESENT_PARAMETERS *pp, int implicit, d3d9_swapchain **out)
{
    *out = NULL;
    if (!pp) return D3DERR_INVALIDCALL;
    d3d9_swapchain *sc = pgl_zalloc(sizeof *sc);
    sc->iface.lpVtbl = (IDirect3DSwapChain9ExVtbl *)&swapchain_vtbl;
    sc->ref = 1; sc->dev = dev; sc->implicit = implicit;
    HRESULT hr = sc_setup(sc, pp);
    if (FAILED(hr)) { free(sc); return hr; }
    if (!implicit) DEV_ADDREF(dev);
    *out = sc;
    return D3D_OK;
}
