/*
 * d3d9_device.c - IDirect3DDevice9(Ex): the state a Direct3D 9 program
 * sets (render, texture stage and sampler states, transforms, lights,
 * material, streams, shaders and their constants), state blocks that
 * record / capture / apply it, resource creation, copies between surfaces
 * (StretchRect, UpdateSurface, GetRenderTargetData, ColorFill), Reset and
 * Present. Drawing itself is d3d9_draw.c.
 */
#include "d3d9_priv.h"

typedef IDirect3DDevice9Ex DEV;
#define D dev_from(iface)
#define LOCK EnterCriticalSection(&d->lock)
#define UNLOCK LeaveCriticalSection(&d->lock)
/* setters write to the device, or to the state block being recorded */
#define TARGET d3d9_state *S = d->recording ? &d->recording->st : &d->st; d3d9_mask *Mk = d->recording ? &d->recording->mask : NULL
#define MARK(f) do { if (Mk) Mk->f = 1; } while (0)

static pgl_driver *g_drv;
static LONG g_drv_lock;
pgl_driver *d3d9_driver(void)
{
    while (InterlockedExchange(&g_drv_lock, 1)) Sleep(0);
    if (!g_drv) g_drv = pgl_driver_create();
    InterlockedExchange(&g_drv_lock, 0);
    return g_drv;
}

static void bind_obj(IUnknown **slot, IUnknown *obj)
{
    if (*slot == obj) return;
    if (obj) IUnknown_AddRef(obj);
    IUnknown *old = *slot;
    *slot = obj;
    if (old) IUnknown_Release(old);
}
#define BIND(slot, obj) bind_obj((IUnknown **)&(slot), (IUnknown *)(obj))

/* The back buffers and the automatic depth buffer belong to the device (their references are the device's):
 * being the render target must not count; any other surface is kept alive while it is set. */
static int surf_owned(d3d9_device *d, d3d9_surface *s) { return s->container == (IUnknown *)&d->iface || (d->nswap && s->container == (IUnknown *)&d->swap[0]->iface); }
static void set_target(d3d9_device *d, d3d9_surface **slot, d3d9_surface *s)
{
    d3d9_surface *old = *slot;
    if (old == s) return;
    if (s && !surf_owned(d, s)) IDirect3DSurface9_AddRef(&s->iface);
    *slot = s;
    if (old && !surf_owned(d, old)) IDirect3DSurface9_Release(&old->iface);
}

static void identity(D3DMATRIX *m) { memset(m, 0, sizeof *m); m->m[0][0] = m->m[1][1] = m->m[2][2] = m->m[3][3] = 1.0f; }
static DWORD f2d(float f) { DWORD v; memcpy(&v, &f, 4); return v; }

void d3d9_state_defaults(d3d9_device *d)
{
    d3d9_state *S = &d->st;
    /* release what is bound */
    for (int i = 0; i < D3D9_SAMPLERS; i++) BIND(S->tex[i], NULL);
    for (int i = 0; i < D3D9_STREAMS; i++) BIND(S->stream[i].vb, NULL);
    BIND(S->ib, NULL); BIND(S->decl, NULL); BIND(S->vs, NULL); BIND(S->ps, NULL);
    memset(S, 0, sizeof *S);
    DWORD *rs = S->rs;
    rs[D3DRS_ZENABLE] = d->auto_ds ? D3DZB_TRUE : D3DZB_FALSE; rs[D3DRS_FILLMODE] = D3DFILL_SOLID; rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD; rs[D3DRS_ZWRITEENABLE] = TRUE;
    rs[D3DRS_LASTPIXEL] = TRUE; rs[D3DRS_SRCBLEND] = D3DBLEND_ONE; rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO; rs[D3DRS_CULLMODE] = D3DCULL_CCW; rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
    rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS; rs[D3DRS_FOGEND] = f2d(1.0f); rs[D3DRS_FOGDENSITY] = f2d(1.0f);
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFFu; rs[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
    rs[D3DRS_CLIPPING] = TRUE; rs[D3DRS_LIGHTING] = TRUE; rs[D3DRS_COLORVERTEX] = TRUE; rs[D3DRS_LOCALVIEWER] = TRUE;
    rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1; rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_POINTSIZE] = f2d(1.0f); rs[D3DRS_POINTSIZE_MIN] = f2d(1.0f); rs[D3DRS_POINTSCALE_A] = f2d(1.0f); rs[D3DRS_POINTSIZE_MAX] = f2d(256.0f);
    rs[D3DRS_MULTISAMPLEANTIALIAS] = TRUE; rs[D3DRS_MULTISAMPLEMASK] = 0xFFFFFFFFu; rs[D3DRS_COLORWRITEENABLE] = 15; rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
    rs[D3DRS_POSITIONDEGREE] = D3DDEGREE_CUBIC; rs[D3DRS_NORMALDEGREE] = D3DDEGREE_LINEAR; rs[D3DRS_MINTESSELLATIONLEVEL] = f2d(1.0f); rs[D3DRS_MAXTESSELLATIONLEVEL] = f2d(1.0f);
    rs[D3DRS_CCW_STENCILFAIL] = rs[D3DRS_CCW_STENCILZFAIL] = rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP; rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;
    rs[D3DRS_COLORWRITEENABLE1] = rs[D3DRS_COLORWRITEENABLE2] = rs[D3DRS_COLORWRITEENABLE3] = 15; rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFFu;
    rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE; rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO; rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
    for (int i = 0; i < 8; i++) {
        DWORD *t = S->tss[i];
        t[D3DTSS_COLOROP] = i ? D3DTOP_DISABLE : D3DTOP_MODULATE; t[D3DTSS_ALPHAOP] = i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1;
        t[D3DTSS_COLORARG1] = t[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE; t[D3DTSS_COLORARG2] = t[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        t[D3DTSS_COLORARG0] = t[D3DTSS_ALPHAARG0] = D3DTA_CURRENT; t[D3DTSS_RESULTARG] = D3DTA_CURRENT; t[D3DTSS_TEXCOORDINDEX] = (DWORD)i;
        identity(&S->texmat[i]);
    }
    for (int i = 0; i < D3D9_SAMPLERS; i++) {
        DWORD *s = S->ss[i];
        s[D3DSAMP_ADDRESSU] = s[D3DSAMP_ADDRESSV] = s[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP; s[D3DSAMP_MAGFILTER] = s[D3DSAMP_MINFILTER] = D3DTEXF_POINT; s[D3DSAMP_MAXANISOTROPY] = 1;
    }
    for (int i = 0; i < 4; i++) identity(&S->world[i]);
    identity(&S->view); identity(&S->proj);
    for (int i = 0; i < D3D9_STREAMS; i++) S->stream[i].freq = 1;
    if (d->rt[0]) {
        S->vp.Width = d->rt[0]->w; S->vp.Height = d->rt[0]->h; S->vp.MaxZ = 1.0f;
        S->scissor.right = (LONG)d->rt[0]->w; S->scissor.bottom = (LONG)d->rt[0]->h;
    }
}

/* ==== IUnknown =========================================================== */
static HRESULT WINAPI dev_QueryInterface(DEV *iface, REFIID iid, void **out)
{
    d3d9_device *d = D;
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DDevice9) || (d->is_ex && IsEqualGUID(iid, &IID_IDirect3DDevice9Ex))) { IDirect3DDevice9Ex_AddRef(iface); *out = iface; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI dev_AddRef(DEV *iface) { return (ULONG)InterlockedIncrement(&D->ref); }

/* References the device holds on itself through objects that are only alive because they are bound: when
 * nothing else is left, unbinding them lets the device go. */
static LONG bound_only_refs(d3d9_device *d)
{
    void *seen[64]; int n = 0; LONG total = 0;
    void *objs[64]; int m = 0;
    d3d9_state *S = &d->st;
    for (int i = 0; i < D3D9_SAMPLERS; i++) if (S->tex[i]) objs[m++] = S->tex[i];
    for (int i = 0; i < D3D9_STREAMS; i++) if (S->stream[i].vb) objs[m++] = S->stream[i].vb;
    if (S->ib) objs[m++] = S->ib;
    if (S->decl) objs[m++] = S->decl;
    if (S->vs) objs[m++] = S->vs;
    if (S->ps) objs[m++] = S->ps;
    for (int i = 0; i < m; i++) {
        int dup = 0, binds = 0;
        for (int k = 0; k < n; k++) if (seen[k] == objs[i]) dup = 1;
        if (dup) continue;
        seen[n++] = objs[i];
        for (int k = 0; k < m; k++) if (objs[k] == objs[i]) binds++;
        if (((struct { void *v; LONG ref; } *)objs[i])->ref == binds) total++;
    }
    return total;
}
static void device_destroy(d3d9_device *d)
{
    d->drv->flush(d->drv);
    d3d9_progs_flush(d, 0);
    if (d->stub_vs) glsl_shader_free(d->stub_vs);
    if (d->stub_fs) glsl_shader_free(d->stub_fs);
    for (int i = 0; i < d->nswap; i++) d3d9_swapchain_destroy(d->swap[i]);
    d3d9_surface_destroy(d->auto_ds);
    free(d->attr_buf); free(d->idx_buf); free(d->uniforms);
    IDirect3D9Ex *parent = d->d3d;
    DeleteCriticalSection(&d->lock);
    free(d);
    if (parent) IDirect3D9Ex_Release(parent);
}
static ULONG WINAPI dev_Release(DEV *iface)
{
    d3d9_device *d = D;
    LONG r = InterlockedDecrement(&d->ref);
    if (r > 0 && !d->recording && r == bound_only_refs(d)) {
        InterlockedIncrement(&d->ref);            /* stay alive while unbinding */
        /* user render targets and depth buffers the device still points at are not ours to keep */
        for (int i = 0; i < 4; i++) set_target(d, &d->rt[i], i == 0 && d->nswap ? d->swap[0]->back : NULL);
        set_target(d, &d->ds, d->auto_ds);
        d3d9_state_defaults(d);
        r = InterlockedDecrement(&d->ref);
    }
    if (r == 0) device_destroy(d);
    return (ULONG)(r < 0 ? 0 : r);
}

/* ==== information, cursor, swap chains =================================== */
static HRESULT WINAPI dev_TestCooperativeLevel(DEV *iface) { (void)iface; return D3D_OK; }
static UINT WINAPI dev_GetAvailableTextureMem(DEV *iface) { (void)iface; return 512u << 20; }
static HRESULT WINAPI dev_EvictManagedResources(DEV *iface) { (void)iface; return D3D_OK; }
static HRESULT WINAPI dev_GetDirect3D(DEV *iface, IDirect3D9 **out) { if (!out) return D3DERR_INVALIDCALL; IDirect3D9Ex_AddRef(D->d3d); *out = (IDirect3D9 *)D->d3d; return D3D_OK; }
static HRESULT WINAPI dev_GetDeviceCaps(DEV *iface, D3DCAPS9 *caps) { return IDirect3D9Ex_GetDeviceCaps(D->d3d, D->cp.AdapterOrdinal, D->cp.DeviceType, caps); }
static HRESULT WINAPI dev_GetDisplayMode(DEV *iface, UINT sc, D3DDISPLAYMODE *m) { if (sc >= (UINT)D->nswap) return D3DERR_INVALIDCALL; return IDirect3DSwapChain9Ex_GetDisplayMode(&D->swap[sc]->iface, m); }
static HRESULT WINAPI dev_GetCreationParameters(DEV *iface, D3DDEVICE_CREATION_PARAMETERS *p) { if (!p) return D3DERR_INVALIDCALL; *p = D->cp; return D3D_OK; }
static HRESULT WINAPI dev_SetCursorProperties(DEV *iface, UINT x, UINT y, IDirect3DSurface9 *bmp) { (void)iface; (void)x; (void)y; return bmp ? D3D_OK : D3DERR_INVALIDCALL; }
static void WINAPI dev_SetCursorPosition(DEV *iface, int x, int y, DWORD flags) { (void)iface; (void)flags; SetCursorPos(x, y); }
static WINBOOL WINAPI dev_ShowCursor(DEV *iface, WINBOOL show) { (void)iface; (void)show; return FALSE; }
static HRESULT WINAPI dev_CreateAdditionalSwapChain(DEV *iface, D3DPRESENT_PARAMETERS *pp, IDirect3DSwapChain9 **out)
{
    d3d9_device *d = D;
    if (!out) return D3DERR_INVALIDCALL;
    *out = NULL;
    if (d->nswap >= 8) return D3DERR_INVALIDCALL;
    d3d9_swapchain *sc;
    HRESULT hr = d3d9_swapchain_create(d, pp, 0, &sc);
    if (FAILED(hr)) return hr;
    LOCK; d->swap[d->nswap++] = sc; UNLOCK;
    *out = (IDirect3DSwapChain9 *)&sc->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetSwapChain(DEV *iface, UINT i, IDirect3DSwapChain9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    if (i >= (UINT)D->nswap) { *out = NULL; return D3DERR_INVALIDCALL; }
    IDirect3DSwapChain9Ex_AddRef(&D->swap[i]->iface);
    *out = (IDirect3DSwapChain9 *)&D->swap[i]->iface;
    return D3D_OK;
}
static UINT WINAPI dev_GetNumberOfSwapChains(DEV *iface) { return (UINT)D->nswap; }

static HRESULT device_reset(d3d9_device *d, D3DPRESENT_PARAMETERS *pp)
{
    if (!pp) return D3DERR_INVALIDCALL;
    LOCK;
    d->drv->flush(d->drv);
    if (d->recording) { IDirect3DStateBlock9_Release(&d->recording->iface); d->recording = NULL; }
    for (int i = 0; i < 4; i++) set_target(d, &d->rt[i], NULL);
    set_target(d, &d->ds, NULL);
    HRESULT hr = d3d9_swapchain_reset(d->swap[0], pp);
    d3d9_surface *nds = NULL;
    if (SUCCEEDED(hr) && pp->EnableAutoDepthStencil)
        hr = d3d9_surface_create(d, pp->BackBufferWidth, pp->BackBufferHeight, pp->AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, (IUnknown *)&d->iface, &nds);
    if (SUCCEEDED(hr)) { d3d9_surface_destroy(d->auto_ds); d->auto_ds = nds; }
    d->rt[0] = d->swap[0]->back; d->ds = d->auto_ds;
    d3d9_state_defaults(d);
    d->in_scene = 0;
    UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_Reset(DEV *iface, D3DPRESENT_PARAMETERS *pp) { return device_reset(D, pp); }
static HRESULT WINAPI dev_Present(DEV *iface, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty)
{
    (void)dirty;
    return d3d9_swapchain_present(D->swap[0], src, dst, wnd);
}
static HRESULT WINAPI dev_GetBackBuffer(DEV *iface, UINT sc, UINT idx, D3DBACKBUFFER_TYPE type, IDirect3DSurface9 **out)
{
    if (sc >= (UINT)D->nswap) { if (out) *out = NULL; return D3DERR_INVALIDCALL; }
    return IDirect3DSwapChain9Ex_GetBackBuffer(&D->swap[sc]->iface, idx, type, out);
}
static HRESULT WINAPI dev_GetRasterStatus(DEV *iface, UINT sc, D3DRASTER_STATUS *rs) { (void)iface; (void)sc; if (!rs) return D3DERR_INVALIDCALL; rs->InVBlank = FALSE; rs->ScanLine = 0; return D3D_OK; }
static HRESULT WINAPI dev_SetDialogBoxMode(DEV *iface, WINBOOL e) { (void)iface; (void)e; return D3D_OK; }
static void WINAPI dev_SetGammaRamp(DEV *iface, UINT sc, DWORD flags, const D3DGAMMARAMP *r) { (void)iface; (void)sc; (void)flags; (void)r; }
static void WINAPI dev_GetGammaRamp(DEV *iface, UINT sc, D3DGAMMARAMP *r)
{
    (void)iface; (void)sc;
    if (r) for (int i = 0; i < 256; i++) r->red[i] = r->green[i] = r->blue[i] = (WORD)(i * 257);
}

/* ==== resources ========================================================== */
static HRESULT WINAPI dev_CreateTexture(DEV *iface, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9 **out, HANDLE *shared)
{
    d3d9_device *d = D; d3d9_texture *t;
    (void)shared;
    if (!out) return D3DERR_INVALIDCALL;
    LOCK; HRESULT hr = d3d9_texture_create(d, 0, w, h, levels, usage, fmt, pool, &t); UNLOCK;
    *out = SUCCEEDED(hr) ? &t->iface.tex : NULL;
    return hr;
}
static HRESULT WINAPI dev_CreateVolumeTexture(DEV *iface, UINT w, UINT h, UINT dp, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9 **out, HANDLE *shared)
{
    (void)iface; (void)w; (void)h; (void)dp; (void)levels; (void)usage; (void)fmt; (void)pool; (void)shared;
    if (out) *out = NULL;
    return D3DERR_NOTAVAILABLE;                   /* volume textures: not supported (README) */
}
static HRESULT WINAPI dev_CreateCubeTexture(DEV *iface, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9 **out, HANDLE *shared)
{
    d3d9_device *d = D; d3d9_texture *t;
    (void)shared;
    if (!out) return D3DERR_INVALIDCALL;
    LOCK; HRESULT hr = d3d9_texture_create(d, 1, edge, edge, levels, usage, fmt, pool, &t); UNLOCK;
    *out = SUCCEEDED(hr) ? &t->iface.cube : NULL;
    return hr;
}
static HRESULT WINAPI dev_CreateVertexBuffer(DEV *iface, UINT size, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9 **out, HANDLE *shared)
{
    d3d9_buffer *b;
    (void)shared;
    if (!out) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_buffer_create(D, 0, size, usage, fvf, D3DFMT_VERTEXDATA, pool, &b);
    *out = SUCCEEDED(hr) ? &b->iface.vb : NULL;
    return hr;
}
static HRESULT WINAPI dev_CreateIndexBuffer(DEV *iface, UINT size, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DIndexBuffer9 **out, HANDLE *shared)
{
    d3d9_buffer *b;
    (void)shared;
    if (!out) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_buffer_create(D, 1, size, usage, 0, fmt, pool, &b);
    *out = SUCCEEDED(hr) ? &b->iface.ib : NULL;
    return hr;
}
static HRESULT make_surface(d3d9_device *d, UINT w, UINT h, D3DFORMAT fmt, DWORD usage, D3DPOOL pool, D3DMULTISAMPLE_TYPE ms, IDirect3DSurface9 **out)
{
    d3d9_surface *s;
    if (!out) return D3DERR_INVALIDCALL;
    *out = NULL;
    const d3d9_fmt_info *fi = d3d9_format(fmt);
    if (!fi) return D3DERR_INVALIDCALL;
    if ((usage & D3DUSAGE_DEPTHSTENCIL) && !fi->depth) return D3DERR_INVALIDCALL;
    if ((usage & D3DUSAGE_RENDERTARGET) && (fi->depth || fi->block)) return D3DERR_INVALIDCALL;
    LOCK; HRESULT hr = d3d9_surface_create(d, w, h, fmt, usage, pool, NULL, &s); UNLOCK;
    if (FAILED(hr)) return hr;
    s->ms = ms;                                   /* accepted, rendered without multisampling */
    *out = &s->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_CreateRenderTarget(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL lockable, IDirect3DSurface9 **out, HANDLE *shared)
{
    (void)q; (void)lockable; (void)shared;
    return make_surface(D, w, h, fmt, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, ms, out);
}
static HRESULT WINAPI dev_CreateDepthStencilSurface(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL discard, IDirect3DSurface9 **out, HANDLE *shared)
{
    (void)q; (void)discard; (void)shared;
    return make_surface(D, w, h, fmt, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, ms, out);
}
static HRESULT WINAPI dev_CreateOffscreenPlainSurface(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9 **out, HANDLE *shared)
{
    (void)shared;
    return make_surface(D, w, h, fmt, 0, pool, D3DMULTISAMPLE_NONE, out);
}
static HRESULT WINAPI dev_UpdateSurface(DEV *iface, IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const POINT *pt)
{
    d3d9_device *d = D;
    if (!src || !dst) return D3DERR_INVALIDCALL;
    d3d9_surface *s = surf_from(src);
    RECT a = { 0, 0, (LONG)s->w, (LONG)s->h }, b;
    if (sr) a = *sr;
    b.left = pt ? pt->x : 0; b.top = pt ? pt->y : 0; b.right = b.left + (a.right - a.left); b.bottom = b.top + (a.bottom - a.top);
    LOCK; HRESULT hr = d3d9_surface_copy(s, &a, surf_from(dst), &b, 0); UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_UpdateTexture(DEV *iface, IDirect3DBaseTexture9 *src, IDirect3DBaseTexture9 *dst)
{
    d3d9_device *d = D;
    if (!src || !dst) return D3DERR_INVALIDCALL;
    d3d9_texture *s = tex_from(src), *t = tex_from(dst);
    if (s->is_cube != t->is_cube) return D3DERR_INVALIDCALL;
    HRESULT hr = D3D_OK;
    LOCK;
    /* the levels that have the same size: the source may have more (larger) levels than the destination */
    UINT skip = 0;
    while (skip < s->levels && (s->surf[0][skip]->w != t->w || s->surf[0][skip]->h != t->h)) skip++;
    if (skip == s->levels) hr = D3DERR_INVALIDCALL;
    for (int f = 0; f < (s->is_cube ? 6 : 1) && SUCCEEDED(hr); f++)
        for (UINT l = 0; l < t->levels && l + skip < s->levels && SUCCEEDED(hr); l++) hr = d3d9_surface_copy(s->surf[f][l + skip], NULL, t->surf[f][l], NULL, 0);
    UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_GetRenderTargetData(DEV *iface, IDirect3DSurface9 *rt, IDirect3DSurface9 *dst)
{
    d3d9_device *d = D;
    if (!rt || !dst) return D3DERR_INVALIDCALL;
    d3d9_surface *a = surf_from(rt), *b = surf_from(dst);
    if (a->w != b->w || a->h != b->h) return D3DERR_INVALIDCALL;
    LOCK; HRESULT hr = d3d9_surface_copy(a, NULL, b, NULL, 0); UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_GetFrontBufferData(DEV *iface, UINT sc, IDirect3DSurface9 *dst)
{
    if (sc >= (UINT)D->nswap) return D3DERR_INVALIDCALL;
    return IDirect3DSwapChain9Ex_GetFrontBufferData(&D->swap[sc]->iface, dst);
}
static HRESULT WINAPI dev_StretchRect(DEV *iface, IDirect3DSurface9 *src, const RECT *sr, IDirect3DSurface9 *dst, const RECT *dr, D3DTEXTUREFILTERTYPE filter)
{
    d3d9_device *d = D;
    if (!src || !dst) return D3DERR_INVALIDCALL;
    LOCK; HRESULT hr = d3d9_surface_copy(surf_from(src), sr, surf_from(dst), dr, filter >= D3DTEXF_LINEAR); UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_ColorFill(DEV *iface, IDirect3DSurface9 *s, const RECT *r, D3DCOLOR c)
{
    d3d9_device *d = D;
    if (!s) return D3DERR_INVALIDCALL;
    LOCK; d3d9_surface_fill(surf_from(s), r, surf_from(s)->fi->alpha ? c : (c | 0xFF000000u)); UNLOCK;
    return D3D_OK;
}

/* ==== render targets, scene, clear ======================================= */
static HRESULT WINAPI dev_SetRenderTarget(DEV *iface, DWORD i, IDirect3DSurface9 *s)
{
    d3d9_device *d = D;
    if (i >= 4 || (i == 0 && !s)) return D3DERR_INVALIDCALL;
    if (s && (surf_from(s)->fi->depth || surf_from(s)->fi->block)) return D3DERR_INVALIDCALL;
    LOCK;
    d->drv->flush(d->drv);
    set_target(d, &d->rt[i], s ? surf_from(s) : NULL);
    if (i == 0) {                                 /* the viewport follows render target 0 */
        d->st.vp.X = d->st.vp.Y = 0; d->st.vp.Width = d->rt[0]->w; d->st.vp.Height = d->rt[0]->h; d->st.vp.MinZ = 0; d->st.vp.MaxZ = 1;
        d->st.scissor.left = d->st.scissor.top = 0; d->st.scissor.right = (LONG)d->rt[0]->w; d->st.scissor.bottom = (LONG)d->rt[0]->h;
    }
    UNLOCK;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetRenderTarget(DEV *iface, DWORD i, IDirect3DSurface9 **out)
{
    if (!out || i >= 4) return D3DERR_INVALIDCALL;
    if (!D->rt[i]) { *out = NULL; return D3DERR_NOTFOUND; }
    IDirect3DSurface9_AddRef(&D->rt[i]->iface);
    *out = &D->rt[i]->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_SetDepthStencilSurface(DEV *iface, IDirect3DSurface9 *s)
{
    d3d9_device *d = D;
    if (s && !surf_from(s)->fi->depth) return D3DERR_INVALIDCALL;
    LOCK;
    d->drv->flush(d->drv);
    set_target(d, &d->ds, s ? surf_from(s) : NULL);
    UNLOCK;
    return D3D_OK;
}
static HRESULT WINAPI dev_GetDepthStencilSurface(DEV *iface, IDirect3DSurface9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    if (!D->ds) { *out = NULL; return D3DERR_NOTFOUND; }
    IDirect3DSurface9_AddRef(&D->ds->iface);
    *out = &D->ds->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_BeginScene(DEV *iface) { if (D->in_scene) return D3DERR_INVALIDCALL; D->in_scene = 1; return D3D_OK; }
static HRESULT WINAPI dev_EndScene(DEV *iface) { if (!D->in_scene) return D3DERR_INVALIDCALL; D->in_scene = 0; return D3D_OK; }
static HRESULT WINAPI dev_Clear(DEV *iface, DWORD n, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    d3d9_device *d = D;
    LOCK; HRESULT hr = d3d9_clear(d, n, rects, flags, color, z, stencil); UNLOCK;
    return hr;
}

/* ==== transforms, viewport, material, lights, clip planes ================ */
static D3DMATRIX *transform_slot(d3d9_state *S, D3DTRANSFORMSTATETYPE t, d3d9_mask *Mk)
{
    if (t == D3DTS_VIEW) { if (Mk) Mk->view = 1; return &S->view; }
    if (t == D3DTS_PROJECTION) { if (Mk) Mk->proj = 1; return &S->proj; }
    if (t >= D3DTS_TEXTURE0 && t <= D3DTS_TEXTURE7) { if (Mk) Mk->texmat[t - D3DTS_TEXTURE0] = 1; return &S->texmat[t - D3DTS_TEXTURE0]; }
    if ((int)t >= 256 && (int)t < 260) { if (Mk) Mk->world[t - 256] = 1; return &S->world[t - 256]; }
    return NULL;
}
static HRESULT WINAPI dev_SetTransform(DEV *iface, D3DTRANSFORMSTATETYPE t, const D3DMATRIX *m)
{
    d3d9_device *d = D; TARGET;
    if (!m) return D3DERR_INVALIDCALL;
    D3DMATRIX *o = transform_slot(S, t, Mk);
    if (o) *o = *m;
    return D3D_OK;                                /* world matrices past 3 (vertex blending) are accepted and unused */
}
static HRESULT WINAPI dev_GetTransform(DEV *iface, D3DTRANSFORMSTATETYPE t, D3DMATRIX *m)
{
    if (!m) return D3DERR_INVALIDCALL;
    D3DMATRIX *o = transform_slot(&D->st, t, NULL);
    if (o) *m = *o; else identity(m);
    return D3D_OK;
}
static HRESULT WINAPI dev_MultiplyTransform(DEV *iface, D3DTRANSFORMSTATETYPE t, const D3DMATRIX *m)
{
    d3d9_device *d = D; TARGET;
    if (!m) return D3DERR_INVALIDCALL;
    D3DMATRIX *o = transform_slot(S, t, Mk), r;
    if (!o) return D3D_OK;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r.m[i][j] = m->m[i][0] * o->m[0][j] + m->m[i][1] * o->m[1][j] + m->m[i][2] * o->m[2][j] + m->m[i][3] * o->m[3][j];
    *o = r;
    return D3D_OK;
}
static HRESULT WINAPI dev_SetViewport(DEV *iface, const D3DVIEWPORT9 *vp) { d3d9_device *d = D; TARGET; if (!vp) return D3DERR_INVALIDCALL; S->vp = *vp; MARK(vp); return D3D_OK; }
static HRESULT WINAPI dev_GetViewport(DEV *iface, D3DVIEWPORT9 *vp) { if (!vp) return D3DERR_INVALIDCALL; *vp = D->st.vp; return D3D_OK; }
static HRESULT WINAPI dev_SetMaterial(DEV *iface, const D3DMATERIAL9 *m) { d3d9_device *d = D; TARGET; if (!m) return D3DERR_INVALIDCALL; S->material = *m; MARK(material); return D3D_OK; }
static HRESULT WINAPI dev_GetMaterial(DEV *iface, D3DMATERIAL9 *m) { if (!m) return D3DERR_INVALIDCALL; *m = D->st.material; return D3D_OK; }
static HRESULT WINAPI dev_SetLight(DEV *iface, DWORD i, const D3DLIGHT9 *l)
{
    d3d9_device *d = D; TARGET;
    if (!l || i >= D3D9_MAX_LIGHTS) return D3DERR_INVALIDCALL;
    if (l->Type < D3DLIGHT_POINT || l->Type > D3DLIGHT_DIRECTIONAL) return D3DERR_INVALIDCALL;
    S->light[i].l = *l; S->light[i].set = TRUE; MARK(light[i]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetLight(DEV *iface, DWORD i, D3DLIGHT9 *l) { if (!l || i >= D3D9_MAX_LIGHTS || !D->st.light[i].set) return D3DERR_INVALIDCALL; *l = D->st.light[i].l; return D3D_OK; }
static HRESULT WINAPI dev_LightEnable(DEV *iface, DWORD i, WINBOOL on)
{
    d3d9_device *d = D; TARGET;
    if (i >= D3D9_MAX_LIGHTS) return D3DERR_INVALIDCALL;
    if (!S->light[i].set) {                       /* the default light: white, directional along +z */
        memset(&S->light[i].l, 0, sizeof S->light[i].l);
        S->light[i].l.Type = D3DLIGHT_DIRECTIONAL; S->light[i].l.Diffuse.r = S->light[i].l.Diffuse.g = S->light[i].l.Diffuse.b = 1.0f; S->light[i].l.Direction.z = 1.0f;
        S->light[i].set = TRUE;
    }
    S->light[i].enabled = on != 0; MARK(light[i]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetLightEnable(DEV *iface, DWORD i, WINBOOL *on) { if (!on || i >= D3D9_MAX_LIGHTS || !D->st.light[i].set) return D3DERR_INVALIDCALL; *on = D->st.light[i].enabled ? 128 : 0; return D3D_OK; }
static HRESULT WINAPI dev_SetClipPlane(DEV *iface, DWORD i, const float *p) { d3d9_device *d = D; TARGET; if (!p || i >= 6) return D3DERR_INVALIDCALL; memcpy(S->clip[i], p, 16); MARK(clip[i]); return D3D_OK; }
static HRESULT WINAPI dev_GetClipPlane(DEV *iface, DWORD i, float *p) { if (!p || i >= 6) return D3DERR_INVALIDCALL; memcpy(p, D->st.clip[i], 16); return D3D_OK; }

/* ==== render, texture stage and sampler states, textures ================= */
static HRESULT WINAPI dev_SetRenderState(DEV *iface, D3DRENDERSTATETYPE s, DWORD v)
{
    d3d9_device *d = D; TARGET;
    if ((UINT)s >= D3D9_RS_COUNT) return D3D_OK;
    S->rs[s] = v; MARK(rs[s]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetRenderState(DEV *iface, D3DRENDERSTATETYPE s, DWORD *v) { if (!v) return D3DERR_INVALIDCALL; *v = (UINT)s < D3D9_RS_COUNT ? D->st.rs[s] : 0; return D3D_OK; }
static int sampler_index(DWORD s) { return s < 16 ? (int)s : (s >= D3DVERTEXTEXTURESAMPLER0 && s <= D3DVERTEXTEXTURESAMPLER3) ? (int)(16 + s - D3DVERTEXTEXTURESAMPLER0) : -1; }
static HRESULT WINAPI dev_GetTexture(DEV *iface, DWORD stage, IDirect3DBaseTexture9 **out)
{
    int i = sampler_index(stage);
    if (!out || i < 0) return D3DERR_INVALIDCALL;
    *out = D->st.tex[i] ? &D->st.tex[i]->iface.base : NULL;
    if (*out) IDirect3DBaseTexture9_AddRef(*out);
    return D3D_OK;
}
static HRESULT WINAPI dev_SetTexture(DEV *iface, DWORD stage, IDirect3DBaseTexture9 *t)
{
    d3d9_device *d = D; TARGET;
    int i = sampler_index(stage);
    if (i < 0) return D3DERR_INVALIDCALL;
    BIND(S->tex[i], t); MARK(tex[i]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetTextureStageState(DEV *iface, DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD *v)
{
    if (!v || stage >= 8 || (UINT)t >= D3D9_TSS_COUNT) return D3DERR_INVALIDCALL;
    *v = D->st.tss[stage][t];
    return D3D_OK;
}
static HRESULT WINAPI dev_SetTextureStageState(DEV *iface, DWORD stage, D3DTEXTURESTAGESTATETYPE t, DWORD v)
{
    d3d9_device *d = D; TARGET;
    if (stage >= 8 || (UINT)t >= D3D9_TSS_COUNT) return D3D_OK;
    S->tss[stage][t] = v; MARK(tss[stage][t]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetSamplerState(DEV *iface, DWORD s, D3DSAMPLERSTATETYPE t, DWORD *v)
{
    int i = sampler_index(s);
    if (!v || i < 0 || (UINT)t >= D3D9_SS_COUNT) return D3DERR_INVALIDCALL;
    *v = D->st.ss[i][t];
    return D3D_OK;
}
static HRESULT WINAPI dev_SetSamplerState(DEV *iface, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v)
{
    d3d9_device *d = D; TARGET;
    int i = sampler_index(s);
    if (i < 0 || (UINT)t >= D3D9_SS_COUNT) return D3D_OK;
    S->ss[i][t] = v; MARK(ss[i][t]);
    return D3D_OK;
}
static HRESULT WINAPI dev_SetClipStatus(DEV *iface, const D3DCLIPSTATUS9 *c) { (void)iface; (void)c; return D3D_OK; }
static HRESULT WINAPI dev_GetClipStatus(DEV *iface, D3DCLIPSTATUS9 *c) { (void)iface; if (!c) return D3DERR_INVALIDCALL; c->ClipUnion = 0; c->ClipIntersection = 0xFFFFFFFFu; return D3D_OK; }
static HRESULT WINAPI dev_ValidateDevice(DEV *iface, DWORD *passes) { (void)iface; if (passes) *passes = 1; return D3D_OK; }
static HRESULT WINAPI dev_SetPaletteEntries(DEV *iface, UINT i, const PALETTEENTRY *e) { (void)iface; (void)i; (void)e; return D3D_OK; }
static HRESULT WINAPI dev_GetPaletteEntries(DEV *iface, UINT i, PALETTEENTRY *e) { (void)iface; (void)i; (void)e; return D3DERR_INVALIDCALL; }
static HRESULT WINAPI dev_SetCurrentTexturePalette(DEV *iface, UINT i) { (void)iface; (void)i; return D3D_OK; }
static HRESULT WINAPI dev_GetCurrentTexturePalette(DEV *iface, UINT *i) { (void)iface; if (i) *i = 0; return D3D_OK; }
static HRESULT WINAPI dev_SetScissorRect(DEV *iface, const RECT *r) { d3d9_device *d = D; TARGET; if (!r) return D3DERR_INVALIDCALL; S->scissor = *r; MARK(scissor); return D3D_OK; }
static HRESULT WINAPI dev_GetScissorRect(DEV *iface, RECT *r) { if (!r) return D3DERR_INVALIDCALL; *r = D->st.scissor; return D3D_OK; }
static HRESULT WINAPI dev_SetSoftwareVertexProcessing(DEV *iface, WINBOOL s) { (void)iface; (void)s; return D3D_OK; }
static WINBOOL WINAPI dev_GetSoftwareVertexProcessing(DEV *iface) { (void)iface; return FALSE; }
static HRESULT WINAPI dev_SetNPatchMode(DEV *iface, float n) { (void)iface; (void)n; return D3D_OK; }
static float WINAPI dev_GetNPatchMode(DEV *iface) { (void)iface; return 0.0f; }

/* ==== drawing ============================================================ */
static HRESULT WINAPI dev_DrawPrimitive(DEV *iface, D3DPRIMITIVETYPE t, UINT start, UINT count)
{
    d3d9_device *d = D;
    LOCK; HRESULT hr = d3d9_draw(d, t, 0, 0, 0, start, count, NULL, 0, NULL, 0, 0); UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_DrawIndexedPrimitive(DEV *iface, D3DPRIMITIVETYPE t, INT base, UINT minv, UINT nv, UINT start, UINT count)
{
    d3d9_device *d = D;
    LOCK; HRESULT hr = d3d9_draw(d, t, base, minv, nv, start, count, NULL, 0, NULL, 0, 1); UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_DrawPrimitiveUP(DEV *iface, D3DPRIMITIVETYPE t, UINT count, const void *data, UINT stride)
{
    d3d9_device *d = D;
    if (!data || !stride) return D3DERR_INVALIDCALL;
    LOCK;
    HRESULT hr = d3d9_draw(d, t, 0, 0, 0, 0, count, data, stride, NULL, 0, 0);
    BIND(d->st.stream[0].vb, NULL); d->st.stream[0].stride = 0;       /* as Direct3D does after a UP draw */
    UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_DrawIndexedPrimitiveUP(DEV *iface, D3DPRIMITIVETYPE t, UINT minv, UINT nv, UINT count, const void *idx, D3DFORMAT ifmt, const void *data, UINT stride)
{
    d3d9_device *d = D;
    if (!data || !stride || !idx) return D3DERR_INVALIDCALL;
    LOCK;
    HRESULT hr = d3d9_draw(d, t, 0, minv, nv, 0, count, data, stride, idx, ifmt, 1);
    BIND(d->st.stream[0].vb, NULL); d->st.stream[0].stride = 0; BIND(d->st.ib, NULL);
    UNLOCK;
    return hr;
}
static HRESULT WINAPI dev_ProcessVertices(DEV *iface, UINT s, UINT dst, UINT n, IDirect3DVertexBuffer9 *b, IDirect3DVertexDeclaration9 *decl, DWORD flags)
{
    (void)iface; (void)s; (void)dst; (void)n; (void)b; (void)decl; (void)flags;
    return D3DERR_NOTAVAILABLE;
}

/* ==== vertex declarations, FVF =========================================== */
void d3d9_fvf_to_decl(DWORD fvf, D3DVERTEXELEMENT9 *el, UINT *count)
{
    UINT n = 0; WORD off = 0;
    #define ADD(type, usage, index, size) do { el[n].Stream = 0; el[n].Offset = off; el[n].Type = (BYTE)(type); el[n].Method = D3DDECLMETHOD_DEFAULT; el[n].Usage = (BYTE)(usage); el[n].UsageIndex = (BYTE)(index); n++; off = (WORD)(off + (size)); } while (0)
    DWORD pos = fvf & D3DFVF_POSITION_MASK;
    if (pos == D3DFVF_XYZRHW) ADD(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0, 16);
    else if (pos == D3DFVF_XYZW) ADD(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0, 16);
    else if (pos) {
        ADD(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0, 12);
        int nb = pos >= D3DFVF_XYZB1 && pos <= D3DFVF_XYZB5 ? (int)((pos - D3DFVF_XYZB1) >> 1) + 1 : 0;
        if (nb) {
            int idx = (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0, w = nb - idx;
            if (w > 0) ADD(D3DDECLTYPE_FLOAT1 + w - 1, D3DDECLUSAGE_BLENDWEIGHT, 0, 4 * w);
            if (idx) ADD((fvf & D3DFVF_LASTBETA_UBYTE4) ? D3DDECLTYPE_UBYTE4 : D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_BLENDINDICES, 0, 4);
        }
    }
    if (fvf & D3DFVF_NORMAL) ADD(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0, 12);
    if (fvf & D3DFVF_PSIZE) ADD(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0, 4);
    if (fvf & D3DFVF_DIFFUSE) ADD(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0, 4);
    if (fvf & D3DFVF_SPECULAR) ADD(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1, 4);
    int ntex = (int)((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT);
    for (int i = 0; i < ntex && i < 8; i++) {
        static const BYTE ty[4] = { D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1 }, sz[4] = { 8, 12, 16, 4 };
        int f = (int)((fvf >> (16 + i * 2)) & 3);
        ADD(ty[f], D3DDECLUSAGE_TEXCOORD, i, sz[f]);
    }
    #undef ADD
    *count = n;
}
static HRESULT WINAPI dev_CreateVertexDeclaration(DEV *iface, const D3DVERTEXELEMENT9 *el, IDirect3DVertexDeclaration9 **out)
{
    d3d9_vdecl *v;
    if (!out || !el) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_vdecl_create(D, el, 0, &v);
    *out = SUCCEEDED(hr) ? &v->iface : NULL;
    return hr;
}
static HRESULT WINAPI dev_SetVertexDeclaration(DEV *iface, IDirect3DVertexDeclaration9 *decl)
{
    d3d9_device *d = D; TARGET;
    BIND(S->decl, decl); S->fvf = decl ? ((d3d9_vdecl *)decl)->fvf : 0; MARK(decl);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetVertexDeclaration(DEV *iface, IDirect3DVertexDeclaration9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = D->st.decl ? &D->st.decl->iface : NULL;
    if (*out) IDirect3DVertexDeclaration9_AddRef(*out);
    return D3D_OK;
}
static HRESULT WINAPI dev_SetFVF(DEV *iface, DWORD fvf)
{
    d3d9_device *d = D; TARGET;
    if (!fvf) return D3D_OK;
    if (S->decl && S->decl->fvf == fvf) return D3D_OK;
    d3d9_vdecl *v;
    HRESULT hr = d3d9_vdecl_create(d, NULL, fvf, &v);
    if (FAILED(hr)) return hr;
    BIND(S->decl, v); S->fvf = fvf; MARK(decl);
    IDirect3DVertexDeclaration9_Release(&v->iface);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetFVF(DEV *iface, DWORD *fvf) { if (!fvf) return D3DERR_INVALIDCALL; *fvf = D->st.fvf; return D3D_OK; }

/* ==== shaders and their constants ======================================== */
static HRESULT WINAPI dev_CreateVertexShader(DEV *iface, const DWORD *code, IDirect3DVertexShader9 **out)
{
    d3d9_shader *s;
    if (!out) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_shader_create(D, 0, code, &s);
    *out = SUCCEEDED(hr) ? &s->iface.vs : NULL;
    return hr;
}
static HRESULT WINAPI dev_SetVertexShader(DEV *iface, IDirect3DVertexShader9 *s) { d3d9_device *d = D; TARGET; BIND(S->vs, s); MARK(vs); return D3D_OK; }
static HRESULT WINAPI dev_GetVertexShader(DEV *iface, IDirect3DVertexShader9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = D->st.vs ? &D->st.vs->iface.vs : NULL;
    if (*out) IDirect3DVertexShader9_AddRef(*out);
    return D3D_OK;
}
static HRESULT WINAPI dev_CreatePixelShader(DEV *iface, const DWORD *code, IDirect3DPixelShader9 **out)
{
    d3d9_shader *s;
    if (!out) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_shader_create(D, 1, code, &s);
    *out = SUCCEEDED(hr) ? &s->iface.ps : NULL;
    return hr;
}
static HRESULT WINAPI dev_SetPixelShader(DEV *iface, IDirect3DPixelShader9 *s) { d3d9_device *d = D; TARGET; BIND(S->ps, s); MARK(ps); return D3D_OK; }
static HRESULT WINAPI dev_GetPixelShader(DEV *iface, IDirect3DPixelShader9 **out)
{
    if (!out) return D3DERR_INVALIDCALL;
    *out = D->st.ps ? &D->st.ps->iface.ps : NULL;
    if (*out) IDirect3DPixelShader9_AddRef(*out);
    return D3D_OK;
}
#define CONSTS(name, field, maskf, max, type, elems) \
static HRESULT WINAPI dev_Set##name(DEV *iface, UINT reg, const type *data, UINT count) \
{ \
    d3d9_device *d = D; TARGET; \
    if (!data || reg >= (max) || count > (max) - reg) return D3DERR_INVALIDCALL; \
    memcpy(S->field[reg], data, sizeof(type) * (elems) * count); \
    if (Mk) memset(&Mk->maskf[reg], 1, count); \
    return D3D_OK; \
} \
static HRESULT WINAPI dev_Get##name(DEV *iface, UINT reg, type *data, UINT count) \
{ \
    if (!data || reg >= (max) || count > (max) - reg) return D3DERR_INVALIDCALL; \
    memcpy(data, D->st.field[reg], sizeof(type) * (elems) * count); \
    return D3D_OK; \
}
CONSTS(VertexShaderConstantF, vs_c, vs_c, 256, float, 4)
CONSTS(VertexShaderConstantI, vs_i, vs_i, 16, int, 4)
CONSTS(PixelShaderConstantF, ps_c, ps_c, 224, float, 4)
CONSTS(PixelShaderConstantI, ps_i, ps_i, 16, int, 4)
#define BCONSTS(name, field, maskf) \
static HRESULT WINAPI dev_Set##name(DEV *iface, UINT reg, const WINBOOL *data, UINT count) \
{ \
    d3d9_device *d = D; TARGET; \
    if (!data || reg >= 16 || count > 16 - reg) return D3DERR_INVALIDCALL; \
    memcpy(&S->field[reg], data, sizeof(WINBOOL) * count); \
    if (Mk) memset(&Mk->maskf[reg], 1, count); \
    return D3D_OK; \
} \
static HRESULT WINAPI dev_Get##name(DEV *iface, UINT reg, WINBOOL *data, UINT count) \
{ \
    if (!data || reg >= 16 || count > 16 - reg) return D3DERR_INVALIDCALL; \
    memcpy(data, &D->st.field[reg], sizeof(WINBOOL) * count); \
    return D3D_OK; \
}
BCONSTS(VertexShaderConstantB, vs_b, vs_b)
BCONSTS(PixelShaderConstantB, ps_b, ps_b)

/* ==== streams ============================================================ */
static HRESULT WINAPI dev_SetStreamSource(DEV *iface, UINT i, IDirect3DVertexBuffer9 *b, UINT off, UINT stride)
{
    d3d9_device *d = D; TARGET;
    if (i >= D3D9_STREAMS) return D3DERR_INVALIDCALL;
    BIND(S->stream[i].vb, b); S->stream[i].offset = off; S->stream[i].stride = stride; MARK(stream[i]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetStreamSource(DEV *iface, UINT i, IDirect3DVertexBuffer9 **b, UINT *off, UINT *stride)
{
    if (i >= D3D9_STREAMS || !b) return D3DERR_INVALIDCALL;
    *b = D->st.stream[i].vb ? &D->st.stream[i].vb->iface.vb : NULL;
    if (*b) IDirect3DVertexBuffer9_AddRef(*b);
    if (off) *off = D->st.stream[i].offset;
    if (stride) *stride = D->st.stream[i].stride;
    return D3D_OK;
}
static HRESULT WINAPI dev_SetStreamSourceFreq(DEV *iface, UINT i, UINT f)
{
    d3d9_device *d = D; TARGET;
    if (i >= D3D9_STREAMS || !f) return D3DERR_INVALIDCALL;
    S->stream[i].freq = f; MARK(freq[i]);
    return D3D_OK;
}
static HRESULT WINAPI dev_GetStreamSourceFreq(DEV *iface, UINT i, UINT *f) { if (i >= D3D9_STREAMS || !f) return D3DERR_INVALIDCALL; *f = D->st.stream[i].freq; return D3D_OK; }
static HRESULT WINAPI dev_SetIndices(DEV *iface, IDirect3DIndexBuffer9 *b) { d3d9_device *d = D; TARGET; BIND(S->ib, b); MARK(ib); return D3D_OK; }
static HRESULT WINAPI dev_GetIndices(DEV *iface, IDirect3DIndexBuffer9 **b)
{
    if (!b) return D3DERR_INVALIDCALL;
    *b = D->st.ib ? &D->st.ib->iface.ib : NULL;
    if (*b) IDirect3DIndexBuffer9_AddRef(*b);
    return D3D_OK;
}
static HRESULT WINAPI dev_DrawRectPatch(DEV *iface, UINT h, const float *s, const D3DRECTPATCH_INFO *i) { (void)iface; (void)h; (void)s; (void)i; return D3DERR_NOTAVAILABLE; }
static HRESULT WINAPI dev_DrawTriPatch(DEV *iface, UINT h, const float *s, const D3DTRIPATCH_INFO *i) { (void)iface; (void)h; (void)s; (void)i; return D3DERR_NOTAVAILABLE; }
static HRESULT WINAPI dev_DeletePatch(DEV *iface, UINT h) { (void)iface; (void)h; return D3DERR_NOTAVAILABLE; }
static HRESULT WINAPI dev_CreateQuery(DEV *iface, D3DQUERYTYPE type, IDirect3DQuery9 **out)
{
    d3d9_query *q = NULL;
    HRESULT hr = d3d9_query_create(D, type, out ? &q : NULL);
    if (out) *out = SUCCEEDED(hr) ? &q->iface : NULL;
    return hr;
}

/* ==== state blocks ======================================================= */
static HRESULT WINAPI sb_QueryInterface(IDirect3DStateBlock9 *i, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3DStateBlock9)) { IDirect3DStateBlock9_AddRef(i); *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI sb_AddRef(IDirect3DStateBlock9 *i) { return (ULONG)InterlockedIncrement(&((d3d9_stateblock *)i)->ref); }
static void sb_unbind(d3d9_state *S)
{
    for (int i = 0; i < D3D9_SAMPLERS; i++) BIND(S->tex[i], NULL);
    for (int i = 0; i < D3D9_STREAMS; i++) BIND(S->stream[i].vb, NULL);
    BIND(S->ib, NULL); BIND(S->decl, NULL); BIND(S->vs, NULL); BIND(S->ps, NULL);
}
static ULONG WINAPI sb_Release(IDirect3DStateBlock9 *i)
{
    d3d9_stateblock *b = (d3d9_stateblock *)i;
    LONG r = InterlockedDecrement(&b->ref);
    if (!r) { d3d9_device *d = b->dev; sb_unbind(&b->st); free(b); IDirect3DDevice9Ex_Release(&d->iface); }
    return (ULONG)r;
}
static HRESULT WINAPI sb_GetDevice(IDirect3DStateBlock9 *i, IDirect3DDevice9 **out)
{
    d3d9_stateblock *b = (d3d9_stateblock *)i;
    if (!out) return D3DERR_INVALIDCALL;
    IDirect3DDevice9Ex_AddRef(&b->dev->iface);
    *out = (IDirect3DDevice9 *)&b->dev->iface;
    return D3D_OK;
}
/* copy the masked parts of src to dst (references follow) */
static void state_copy(d3d9_state *dst, const d3d9_state *src, const d3d9_mask *m)
{
    for (int i = 0; i < D3D9_RS_COUNT; i++) if (m->rs[i]) dst->rs[i] = src->rs[i];
    for (int s = 0; s < 8; s++) for (int i = 0; i < D3D9_TSS_COUNT; i++) if (m->tss[s][i]) dst->tss[s][i] = src->tss[s][i];
    for (int s = 0; s < D3D9_SAMPLERS; s++) for (int i = 0; i < D3D9_SS_COUNT; i++) if (m->ss[s][i]) dst->ss[s][i] = src->ss[s][i];
    for (int i = 0; i < 4; i++) if (m->world[i]) dst->world[i] = src->world[i];
    if (m->view) dst->view = src->view;
    if (m->proj) dst->proj = src->proj;
    for (int i = 0; i < 8; i++) if (m->texmat[i]) dst->texmat[i] = src->texmat[i];
    if (m->vp) dst->vp = src->vp;
    if (m->scissor) dst->scissor = src->scissor;
    if (m->material) dst->material = src->material;
    for (int i = 0; i < D3D9_MAX_LIGHTS; i++) if (m->light[i]) dst->light[i] = src->light[i];
    for (int i = 0; i < 6; i++) if (m->clip[i]) memcpy(dst->clip[i], src->clip[i], 16);
    for (int i = 0; i < D3D9_SAMPLERS; i++) if (m->tex[i]) BIND(dst->tex[i], src->tex[i]);
    for (int i = 0; i < D3D9_STREAMS; i++) {
        if (m->stream[i]) { BIND(dst->stream[i].vb, src->stream[i].vb); dst->stream[i].offset = src->stream[i].offset; dst->stream[i].stride = src->stream[i].stride; }
        if (m->freq[i]) dst->stream[i].freq = src->stream[i].freq;
    }
    if (m->ib) BIND(dst->ib, src->ib);
    if (m->decl) { BIND(dst->decl, src->decl); dst->fvf = src->fvf; }
    if (m->vs) BIND(dst->vs, src->vs);
    if (m->ps) BIND(dst->ps, src->ps);
    for (int i = 0; i < 256; i++) if (m->vs_c[i]) memcpy(dst->vs_c[i], src->vs_c[i], 16);
    for (int i = 0; i < 224; i++) if (m->ps_c[i]) memcpy(dst->ps_c[i], src->ps_c[i], 16);
    for (int i = 0; i < 16; i++) {
        if (m->vs_i[i]) memcpy(dst->vs_i[i], src->vs_i[i], 16);
        if (m->ps_i[i]) memcpy(dst->ps_i[i], src->ps_i[i], 16);
        if (m->vs_b[i]) dst->vs_b[i] = src->vs_b[i];
        if (m->ps_b[i]) dst->ps_b[i] = src->ps_b[i];
    }
}
static HRESULT WINAPI sb_Capture(IDirect3DStateBlock9 *i)
{
    d3d9_stateblock *b = (d3d9_stateblock *)i;
    d3d9_device *d = b->dev;
    LOCK; state_copy(&b->st, &d->st, &b->mask); UNLOCK;
    return D3D_OK;
}
static HRESULT WINAPI sb_Apply(IDirect3DStateBlock9 *i)
{
    d3d9_stateblock *b = (d3d9_stateblock *)i;
    d3d9_device *d = b->dev;
    if (d->recording) return D3DERR_INVALIDCALL;
    LOCK; state_copy(&d->st, &b->st, &b->mask); UNLOCK;
    return D3D_OK;
}
static const IDirect3DStateBlock9Vtbl stateblock_vtbl = { sb_QueryInterface, sb_AddRef, sb_Release, sb_GetDevice, sb_Capture, sb_Apply };
static d3d9_stateblock *sb_new(d3d9_device *d)
{
    d3d9_stateblock *b = pgl_zalloc(sizeof *b);
    b->iface.lpVtbl = (IDirect3DStateBlock9Vtbl *)&stateblock_vtbl;
    b->ref = 1; b->dev = d;
    IDirect3DDevice9Ex_AddRef(&d->iface);
    return b;
}
static HRESULT WINAPI dev_CreateStateBlock(DEV *iface, D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9 **out)
{
    d3d9_device *d = D;
    if (!out || type < D3DSBT_ALL || type > D3DSBT_VERTEXSTATE) return D3DERR_INVALIDCALL;
    d3d9_stateblock *b = sb_new(d);
    d3d9_mask *m = &b->mask;
    if (type == D3DSBT_ALL) memset(m, 1, sizeof *m);
    else {
        memset(m->rs, 1, sizeof m->rs);
        if (type == D3DSBT_PIXELSTATE) {
            memset(m->tss, 1, sizeof m->tss);
            for (int s = 0; s < 16; s++) memset(m->ss[s], 1, sizeof m->ss[s]);
            m->ps = 1; memset(m->ps_c, 1, sizeof m->ps_c); memset(m->ps_i, 1, sizeof m->ps_i); memset(m->ps_b, 1, sizeof m->ps_b);
        } else {
            for (int s = 16; s < D3D9_SAMPLERS; s++) memset(m->ss[s], 1, sizeof m->ss[s]);
            m->vs = m->decl = 1; memset(m->vs_c, 1, sizeof m->vs_c); memset(m->vs_i, 1, sizeof m->vs_i); memset(m->vs_b, 1, sizeof m->vs_b);
            memset(m->light, 1, sizeof m->light); memset(m->freq, 1, sizeof m->freq);
            for (int s = 0; s < 8; s++) m->tss[s][D3DTSS_TEXCOORDINDEX] = m->tss[s][D3DTSS_TEXTURETRANSFORMFLAGS] = 1;
        }
    }
    sb_Capture(&b->iface);
    *out = &b->iface;
    return D3D_OK;
}
static HRESULT WINAPI dev_BeginStateBlock(DEV *iface)
{
    d3d9_device *d = D;
    if (d->recording) return D3DERR_INVALIDCALL;
    d->recording = sb_new(d);
    return D3D_OK;
}
static HRESULT WINAPI dev_EndStateBlock(DEV *iface, IDirect3DStateBlock9 **out)
{
    d3d9_device *d = D;
    if (!d->recording || !out) return D3DERR_INVALIDCALL;
    *out = &d->recording->iface;
    d->recording = NULL;
    return D3D_OK;
}

/* ==== IDirect3DDevice9Ex ================================================= */
static HRESULT WINAPI dev_SetConvolutionMonoKernel(DEV *iface, UINT w, UINT h, float *r, float *c) { (void)iface; (void)w; (void)h; (void)r; (void)c; return D3DERR_NOTAVAILABLE; }
static HRESULT WINAPI dev_ComposeRects(DEV *iface, IDirect3DSurface9 *s, IDirect3DSurface9 *t, IDirect3DVertexBuffer9 *sd, UINT n, IDirect3DVertexBuffer9 *dd, D3DCOMPOSERECTSOP op, INT x, INT y)
{
    (void)iface; (void)s; (void)t; (void)sd; (void)n; (void)dd; (void)op; (void)x; (void)y;
    return D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI dev_PresentEx(DEV *iface, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty, DWORD flags)
{
    (void)dirty; (void)flags;
    return d3d9_swapchain_present(D->swap[0], src, dst, wnd);
}
static HRESULT WINAPI dev_GetGPUThreadPriority(DEV *iface, INT *p) { (void)iface; if (p) *p = 0; return D3D_OK; }
static HRESULT WINAPI dev_SetGPUThreadPriority(DEV *iface, INT p) { (void)iface; (void)p; return D3D_OK; }
static HRESULT WINAPI dev_WaitForVBlank(DEV *iface, UINT sc) { (void)iface; (void)sc; Sleep(16); return D3D_OK; }
static HRESULT WINAPI dev_CheckResourceResidency(DEV *iface, IDirect3DResource9 **r, UINT32 n) { (void)iface; (void)r; (void)n; return S_OK; }
static HRESULT WINAPI dev_SetMaximumFrameLatency(DEV *iface, UINT n) { (void)iface; (void)n; return D3D_OK; }
static HRESULT WINAPI dev_GetMaximumFrameLatency(DEV *iface, UINT *n) { (void)iface; if (n) *n = 1; return D3D_OK; }
static HRESULT WINAPI dev_CheckDeviceState(DEV *iface, HWND w) { (void)iface; (void)w; return D3D_OK; }
static HRESULT WINAPI dev_CreateRenderTargetEx(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL lockable, IDirect3DSurface9 **out, HANDLE *shared, DWORD usage)
{
    (void)q; (void)lockable; (void)shared; (void)usage;
    return make_surface(D, w, h, fmt, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, ms, out);
}
static HRESULT WINAPI dev_CreateOffscreenPlainSurfaceEx(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, IDirect3DSurface9 **out, HANDLE *shared, DWORD usage)
{
    (void)shared; (void)usage;
    return make_surface(D, w, h, fmt, 0, pool, D3DMULTISAMPLE_NONE, out);
}
static HRESULT WINAPI dev_CreateDepthStencilSurfaceEx(DEV *iface, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD q, WINBOOL discard, IDirect3DSurface9 **out, HANDLE *shared, DWORD usage)
{
    (void)q; (void)discard; (void)shared; (void)usage;
    return make_surface(D, w, h, fmt, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, ms, out);
}
static HRESULT WINAPI dev_ResetEx(DEV *iface, D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *mode) { (void)mode; return device_reset(D, pp); }
static HRESULT WINAPI dev_GetDisplayModeEx(DEV *iface, UINT sc, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *rot)
{
    if (sc >= (UINT)D->nswap) return D3DERR_INVALIDCALL;
    return IDirect3DSwapChain9Ex_GetDisplayModeEx(&D->swap[sc]->iface, m, rot);
}

#define V(n) .n = dev_##n
static const IDirect3DDevice9ExVtbl device_vtbl = {
    V(QueryInterface), V(AddRef), V(Release), V(TestCooperativeLevel), V(GetAvailableTextureMem), V(EvictManagedResources), V(GetDirect3D), V(GetDeviceCaps),
    V(GetDisplayMode), V(GetCreationParameters), V(SetCursorProperties), V(SetCursorPosition), V(ShowCursor), V(CreateAdditionalSwapChain), V(GetSwapChain),
    V(GetNumberOfSwapChains), V(Reset), V(Present), V(GetBackBuffer), V(GetRasterStatus), V(SetDialogBoxMode), V(SetGammaRamp), V(GetGammaRamp), V(CreateTexture),
    V(CreateVolumeTexture), V(CreateCubeTexture), V(CreateVertexBuffer), V(CreateIndexBuffer), V(CreateRenderTarget), V(CreateDepthStencilSurface), V(UpdateSurface),
    V(UpdateTexture), V(GetRenderTargetData), V(GetFrontBufferData), V(StretchRect), V(ColorFill), V(CreateOffscreenPlainSurface), V(SetRenderTarget), V(GetRenderTarget),
    V(SetDepthStencilSurface), V(GetDepthStencilSurface), V(BeginScene), V(EndScene), V(Clear), V(SetTransform), V(GetTransform), V(MultiplyTransform), V(SetViewport),
    V(GetViewport), V(SetMaterial), V(GetMaterial), V(SetLight), V(GetLight), V(LightEnable), V(GetLightEnable), V(SetClipPlane), V(GetClipPlane), V(SetRenderState),
    V(GetRenderState), V(CreateStateBlock), V(BeginStateBlock), V(EndStateBlock), V(SetClipStatus), V(GetClipStatus), V(GetTexture), V(SetTexture),
    V(GetTextureStageState), V(SetTextureStageState), V(GetSamplerState), V(SetSamplerState), V(ValidateDevice), V(SetPaletteEntries), V(GetPaletteEntries),
    V(SetCurrentTexturePalette), V(GetCurrentTexturePalette), V(SetScissorRect), V(GetScissorRect), V(SetSoftwareVertexProcessing), V(GetSoftwareVertexProcessing),
    V(SetNPatchMode), V(GetNPatchMode), V(DrawPrimitive), V(DrawIndexedPrimitive), V(DrawPrimitiveUP), V(DrawIndexedPrimitiveUP), V(ProcessVertices),
    V(CreateVertexDeclaration), V(SetVertexDeclaration), V(GetVertexDeclaration), V(SetFVF), V(GetFVF), V(CreateVertexShader), V(SetVertexShader), V(GetVertexShader),
    V(SetVertexShaderConstantF), V(GetVertexShaderConstantF), V(SetVertexShaderConstantI), V(GetVertexShaderConstantI), V(SetVertexShaderConstantB),
    V(GetVertexShaderConstantB), V(SetStreamSource), V(GetStreamSource), V(SetStreamSourceFreq), V(GetStreamSourceFreq), V(SetIndices), V(GetIndices),
    V(CreatePixelShader), V(SetPixelShader), V(GetPixelShader), V(SetPixelShaderConstantF), V(GetPixelShaderConstantF), V(SetPixelShaderConstantI),
    V(GetPixelShaderConstantI), V(SetPixelShaderConstantB), V(GetPixelShaderConstantB), V(DrawRectPatch), V(DrawTriPatch), V(DeletePatch), V(CreateQuery),
    V(SetConvolutionMonoKernel), V(ComposeRects), V(PresentEx), V(GetGPUThreadPriority), V(SetGPUThreadPriority), V(WaitForVBlank), V(CheckResourceResidency),
    V(SetMaximumFrameLatency), V(GetMaximumFrameLatency), V(CheckDeviceState), V(CreateRenderTargetEx), V(CreateOffscreenPlainSurfaceEx),
    V(CreateDepthStencilSurfaceEx), V(ResetEx), V(GetDisplayModeEx),
};

HRESULT d3d9_device_create(IDirect3D9Ex *d3d, int is_ex, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp, d3d9_device **out)
{
    *out = NULL;
    if (!pp) return D3DERR_INVALIDCALL;
    pgl_driver *drv = d3d9_driver();
    if (!drv) return D3DERR_NOTAVAILABLE;
    d3d9_device *d = pgl_zalloc(sizeof *d);
    d->iface.lpVtbl = (IDirect3DDevice9ExVtbl *)&device_vtbl;
    d->ref = 1; d->d3d = d3d; d->is_ex = is_ex; d->drv = drv;
    d->cp.AdapterOrdinal = adapter; d->cp.DeviceType = type; d->cp.hFocusWindow = focus ? focus : pp->hDeviceWindow; d->cp.BehaviorFlags = flags;
    InitializeCriticalSection(&d->lock);
    HRESULT hr = d3d9_swapchain_create(d, pp, 1, &d->swap[0]);
    if (SUCCEEDED(hr)) {
        d->nswap = 1;
        if (pp->EnableAutoDepthStencil) hr = d3d9_surface_create(d, pp->BackBufferWidth, pp->BackBufferHeight, pp->AutoDepthStencilFormat, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, (IUnknown *)&d->iface, &d->auto_ds);
    }
    if (FAILED(hr)) { for (int i = 0; i < d->nswap; i++) d3d9_swapchain_destroy(d->swap[i]); DeleteCriticalSection(&d->lock); free(d); return hr; }
    d->rt[0] = d->swap[0]->back; d->ds = d->auto_ds;
    d3d9_state_defaults(d);
    IDirect3D9Ex_AddRef(d3d);
    *out = d;
    return D3D_OK;
}
