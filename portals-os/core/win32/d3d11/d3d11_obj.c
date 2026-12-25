/*
 * d3d11_obj.c - the objects of d3d11.dll (buffers, 2D textures, views,
 * state objects, input layouts, shaders, queries) and ID3D11Device, which
 * creates them. Everything a view or a draw needs later is kept as plain
 * data here; the immediate context (d3d11_ctx.c) turns it into driver
 * calls (win32/opengl/src/drv.h).
 */
#include "d3d11_priv.h"
#include <stdio.h>
#include <stdarg.h>

/* {5052544C-0011-4D3D-8B1F-4F424A454354}: QueryInterface for this id tells our own objects from foreign ones */
const GUID IID_PortalsD3D11Object = { 0x5052544c, 0x0011, 0x4d3d, { 0x8b, 0x1f, 0x4f, 0x42, 0x4a, 0x45, 0x43, 0x54 } };

void d3d11_trace(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    OutputDebugStringA(buf);
}

/* ==== ID3D11DeviceChild, shared by every object ========================== */
static const GUID *const kind_iid[K_COUNT][3] = {
    [K_BUFFER] = { &IID_ID3D11Buffer, &IID_ID3D11Resource }, [K_TEX2D] = { &IID_ID3D11Texture2D, &IID_ID3D11Resource },
    [K_SRV] = { &IID_ID3D11ShaderResourceView, &IID_ID3D11View }, [K_RTV] = { &IID_ID3D11RenderTargetView, &IID_ID3D11View },
    [K_DSV] = { &IID_ID3D11DepthStencilView, &IID_ID3D11View }, [K_SAMPLER] = { &IID_ID3D11SamplerState }, [K_BLEND] = { &IID_ID3D11BlendState },
    [K_DEPTHSTENCIL] = { &IID_ID3D11DepthStencilState }, [K_RASTERIZER] = { &IID_ID3D11RasterizerState }, [K_LAYOUT] = { &IID_ID3D11InputLayout },
    [K_VS] = { &IID_ID3D11VertexShader }, [K_PS] = { &IID_ID3D11PixelShader }, [K_QUERY] = { &IID_ID3D11Query, &IID_ID3D11Asynchronous },
};
static HRESULT WINAPI obj_QueryInterface(d3d_obj *o, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    int ok = IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D11DeviceChild) || IsEqualGUID(iid, &IID_PortalsD3D11Object);
    for (int i = 0; i < 3 && !ok; i++) if (kind_iid[o->kind][i] && IsEqualGUID(iid, kind_iid[o->kind][i])) ok = 1;
    if (!ok && o->kind == K_TEX2D && (IsEqualGUID(iid, &IID_IDXGISurface) || IsEqualGUID(iid, &IID_IDXGISurface1) || IsEqualGUID(iid, &IID_IDXGIDeviceSubObject) || IsEqualGUID(iid, &IID_IDXGIObject))) {
        d3d11_tex2d *t = (d3d11_tex2d *)o;           /* Direct2D draws on textures through this one */
        if (t->nsub == 1 && !t->fi->block && !t->fi->depth) { t->surface.vtbl = dxgi_surface_vtbl; t->surface.tex = t; InterlockedIncrement(&o->ref); *out = &t->surface; return S_OK; }
    }
    if (!ok) { *out = NULL; return E_NOINTERFACE; }
    InterlockedIncrement(&o->ref);
    *out = o;
    return S_OK;
}
/* References: `ref` counts the application's (and holds one device reference while it is not zero); `bind` counts
 * the uses inside the library - a state slot of the context, a view of a resource. An object lives while either is
 * not zero, so a program may release a view it has bound and keep drawing, as on Windows. */
static void obj_free(d3d_obj *o)
{
    if (o->destroy) o->destroy(o);
    free(o);
}
static ULONG WINAPI obj_AddRef(d3d_obj *o)
{
    LONG r = InterlockedIncrement(&o->ref);
    if (r == 1) d3d11_dev_addref(o->dev);
    return (ULONG)r;
}
static ULONG WINAPI obj_Release(d3d_obj *o)
{
    LONG r = InterlockedDecrement(&o->ref);
    if (!r) {
        d3d11_device *d = o->dev;
        LOCK(d);
        if (!o->bind) obj_free(o);
        UNLOCK(d);
        d3d11_dev_release(d);
    }
    return (ULONG)r;
}
void d3d11_bind_ref(d3d_obj *o) { if (o) o->bind++; }
void d3d11_bind_unref(d3d_obj *o) { if (o && --o->bind == 0 && o->ref == 0) obj_free(o); }
static void WINAPI obj_GetDevice(d3d_obj *o, ID3D11Device **out) { if (out) { d3d11_dev_addref(o->dev); *out = (ID3D11Device *)o->dev; } }
static HRESULT WINAPI obj_GetPrivateData(d3d_obj *o, REFGUID g, UINT *size, void *data) { (void)o; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI obj_SetPrivateData(d3d_obj *o, REFGUID g, UINT size, const void *data) { (void)o; (void)g; (void)size; (void)data; return S_OK; }      /* debug names: accepted, not kept */
static HRESULT WINAPI obj_SetPrivateDataInterface(d3d_obj *o, REFGUID g, const IUnknown *u) { (void)o; (void)g; (void)u; return S_OK; }
#define OBJ_METHODS (void *)obj_QueryInterface, (void *)obj_AddRef, (void *)obj_Release, (void *)obj_GetDevice, (void *)obj_GetPrivateData, (void *)obj_SetPrivateData, (void *)obj_SetPrivateDataInterface

void *d3d11_obj_new(d3d11_device *dev, int kind, size_t size, void *const *vtbl, void (*destroy)(d3d_obj *))
{
    d3d_obj *o = pgl_zalloc(size);
    o->vtbl = vtbl; o->ref = 1; o->kind = kind; o->dev = dev; o->destroy = destroy;
    d3d11_dev_addref(dev);
    return o;
}
/* one of ours of the kind wanted, or NULL */
static void *as_kind(void *iface, int kind) { d3d_obj *o = iface; return o && o->kind == kind ? o : NULL; }

/* ==== buffers ============================================================ */
static void WINAPI res_GetType(d3d_obj *o, D3D11_RESOURCE_DIMENSION *t) { if (t) *t = o->kind == K_BUFFER ? D3D11_RESOURCE_DIMENSION_BUFFER : D3D11_RESOURCE_DIMENSION_TEXTURE2D; }
static void WINAPI res_SetEvictionPriority(d3d_obj *o, UINT p) { (void)o; (void)p; }
static UINT WINAPI res_GetEvictionPriority(d3d_obj *o) { (void)o; return 0; }
static void WINAPI buf_GetDesc(d3d11_buffer *b, D3D11_BUFFER_DESC *d) { if (d) *d = b->desc; }
static void *const buffer_vtbl[] = { OBJ_METHODS, (void *)res_GetType, (void *)res_SetEvictionPriority, (void *)res_GetEvictionPriority, (void *)buf_GetDesc };
static void buffer_destroy(d3d_obj *o) { free(((d3d11_buffer *)o)->data); }

static HRESULT WINAPI dev_CreateBuffer(ID3D11Device *iface, const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, ID3D11Buffer **out)
{
    if (!desc || !desc->ByteWidth || desc->ByteWidth > (512u << 20)) return E_INVALIDARG;
    if (desc->BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT)) return E_INVALIDARG;       /* no compute, no stream output */
    if (!out) return S_FALSE;
    d3d11_buffer *b = d3d11_obj_new(dev_of(iface), K_BUFFER, sizeof *b, buffer_vtbl, buffer_destroy);
    b->desc = *desc;
    b->data = calloc(1, (size_t)desc->ByteWidth + 16);
    if (!b->data) { obj_Release(&b->o); return E_OUTOFMEMORY; }
    if (init && init->pSysMem) memcpy(b->data, init->pSysMem, desc->ByteWidth);
    *out = (ID3D11Buffer *)b;
    return S_OK;
}

/* ==== 2D textures ======================================================== */
void d3d11_tex_dims(const d3d11_tex2d *t, int sub, UINT *w, UINT *h)
{
    UINT mip = (UINT)sub % t->desc.MipLevels;
    *w = PGL_MAX(1u, t->desc.Width >> mip); *h = PGL_MAX(1u, t->desc.Height >> mip);
}
static void WINAPI tex_GetDesc(d3d11_tex2d *t, D3D11_TEXTURE2D_DESC *d) { if (d) *d = t->desc; }
static void *const tex2d_vtbl[] = { OBJ_METHODS, (void *)res_GetType, (void *)res_SetEvictionPriority, (void *)res_GetEvictionPriority, (void *)tex_GetDesc };
static void tex2d_destroy(d3d_obj *o)
{
    d3d11_tex2d *t = (d3d11_tex2d *)o;
    pgl_driver *drv = o->dev->drv;
    if (t->drv) drv->texture_destroy(drv, t->drv);
    for (int i = 0; i < t->nsub; i++) {
        if (t->img[i] && !(t->img_borrowed && i == 0)) drv->image_destroy(drv, t->img[i]);
        free(t->map_mem[i]);
    }
}
static void tex_upload(d3d11_tex2d *t, int sub, const void *data, UINT pitch)
{
    UINT w, h;
    d3d11_tex_dims(t, sub, &w, &h);
    u32 *tmp = malloc((size_t)w * h * 4);
    if (!tmp) return;
    d3d11_to_image(t->fi, data, pitch, tmp, w, h);
    t->o.dev->drv->image_write(t->o.dev->drv, t->img[sub], 0, 0, (int)w, (int)h, tmp, (int)w);
    free(tmp);
}
HRESULT d3d11_tex2d_create(d3d11_device *dev, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, pgl_winchain *chain, d3d11_tex2d **out)
{
    const d3d11_fmt *fi = d3d11_format(desc->Format);
    *out = NULL;
    if (!fi) { d3d11_trace("d3d11: CreateTexture2D: DXGI_FORMAT %u is not supported\n", (unsigned)desc->Format); return E_INVALIDARG; }
    if (!desc->Width || !desc->Height || desc->Width > PGL_MAX_TEX_SIZE || desc->Height > PGL_MAX_TEX_SIZE) return E_INVALIDARG;
    int cube = (desc->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
    if (desc->ArraySize != (cube ? 6u : 1u)) { d3d11_trace("d3d11: CreateTexture2D: texture arrays are not supported (ArraySize %u)\n", desc->ArraySize); return E_INVALIDARG; }
    if (desc->SampleDesc.Count > 1) { d3d11_trace("d3d11: CreateTexture2D: no multisampling (Count %u)\n", desc->SampleDesc.Count); return E_INVALIDARG; }
    if (fi->depth && (desc->BindFlags & D3D11_BIND_RENDER_TARGET)) return E_INVALIDARG;
    if (!fi->depth && (desc->BindFlags & D3D11_BIND_DEPTH_STENCIL)) return E_INVALIDARG;
    if (fi->block && (desc->BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL))) return E_INVALIDARG;
    UINT full = 1;
    while ((desc->Width >> full) || (desc->Height >> full)) full++;
    UINT mips = desc->MipLevels ? desc->MipLevels : full;
    if (mips > full || mips > PGL_MAX_LEVELS) return E_INVALIDARG;
    d3d11_tex2d *t = d3d11_obj_new(dev, K_TEX2D, sizeof *t, tex2d_vtbl, tex2d_destroy);
    t->desc = *desc; t->desc.MipLevels = mips; t->desc.SampleDesc.Count = 1; t->desc.SampleDesc.Quality = 0;
    t->fi = fi; t->cube = cube; t->nsub = (int)(mips * desc->ArraySize);
    LOCK(dev);
    for (int i = 0; i < t->nsub; i++) {
        UINT w, h;
        d3d11_tex_dims(t, i, &w, &h);
        if (chain && i == 0) { t->img[0] = winchain_back(chain); t->img_borrowed = 1; }
        else t->img[i] = dev->drv->image_create(dev->drv, (int)w, (int)h, fi->depth ? PGL_FMT_D24S8 : PGL_FMT_BGRA8);
        if (!t->img[i]) { UNLOCK(dev); obj_Release(&t->o); return E_OUTOFMEMORY; }
        if (init && init[i].pSysMem) tex_upload(t, i, init[i].pSysMem, init[i].SysMemPitch ? init[i].SysMemPitch : d3d11_pitch(fi, w));
    }
    UNLOCK(dev);
    *out = t;
    return S_OK;
}
static HRESULT WINAPI dev_CreateTexture2D(ID3D11Device *iface, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    d3d11_tex2d *t;
    if (!desc) return E_INVALIDARG;
    HRESULT hr = d3d11_tex2d_create(dev_of(iface), desc, init, NULL, &t);
    if (FAILED(hr)) return hr;
    if (!out) { obj_Release(&t->o); return S_FALSE; }
    *out = (ID3D11Texture2D *)t;
    return S_OK;
}
static HRESULT WINAPI dev_CreateTexture1D(ID3D11Device *iface, const D3D11_TEXTURE1D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture1D **out)
{ (void)iface; (void)desc; (void)init; if (out) *out = NULL; d3d11_trace("d3d11: 1D textures are not supported\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateTexture3D(ID3D11Device *iface, const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture3D **out)
{ (void)iface; (void)desc; (void)init; if (out) *out = NULL; d3d11_trace("d3d11: 3D textures are not supported\n"); return E_NOTIMPL; }

/* ==== views ============================================================== */
static void WINAPI view_GetResource(d3d11_view *v, ID3D11Resource **out) { if (out) { obj_AddRef(v->res); *out = (ID3D11Resource *)v->res; } }
static void WINAPI view_GetDesc(d3d11_view *v, void *d)
{
    if (!d) return;
    if (v->o.kind == K_SRV) memcpy(d, &v->desc.srv, sizeof v->desc.srv);
    else if (v->o.kind == K_RTV) memcpy(d, &v->desc.rtv, sizeof v->desc.rtv);
    else memcpy(d, &v->desc.dsv, sizeof v->desc.dsv);
}
static void *const view_vtbl[] = { OBJ_METHODS, (void *)view_GetResource, (void *)view_GetDesc };
static void view_destroy(d3d_obj *o) { d3d11_bind_unref(((d3d11_view *)o)->res); }

static d3d11_view *view_new(d3d11_device *dev, int kind, d3d11_tex2d *t)
{
    d3d11_view *v = d3d11_obj_new(dev, kind, sizeof *v, view_vtbl, view_destroy);
    v->res = &t->o; v->tex = t;
    d3d11_bind_ref(&t->o);
    return v;
}
static HRESULT WINAPI dev_CreateShaderResourceView(ID3D11Device *iface, ID3D11Resource *res, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc, ID3D11ShaderResourceView **out)
{
    d3d11_device *dev = dev_of(iface);
    d3d11_tex2d *t = as_kind(res, K_TEX2D);
    if (!t) { d3d11_trace("d3d11: CreateShaderResourceView: only 2D and cube textures can be sampled (no buffer views)\n"); return E_INVALIDARG; }
    UINT first = 0, levels = t->desc.MipLevels;
    if (desc) {
        if (desc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && !t->cube) { first = desc->Texture2D.MostDetailedMip; levels = desc->Texture2D.MipLevels; }
        else if (desc->ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE && t->cube) { first = desc->TextureCube.MostDetailedMip; levels = desc->TextureCube.MipLevels; }
        else return E_INVALIDARG;
        if (first >= t->desc.MipLevels) return E_INVALIDARG;
        if (levels == (UINT)-1 || first + levels > t->desc.MipLevels) levels = t->desc.MipLevels - first;
    }
    if (!out) return S_FALSE;
    d3d11_view *v = view_new(dev, K_SRV, t);
    v->mip = (int)first; v->levels = (int)levels;
    if (desc) v->desc.srv = *desc;
    else {
        v->desc.srv.Format = t->desc.Format; v->desc.srv.ViewDimension = t->cube ? D3D11_SRV_DIMENSION_TEXTURECUBE : D3D11_SRV_DIMENSION_TEXTURE2D;
        v->desc.srv.Texture2D.MostDetailedMip = 0; v->desc.srv.Texture2D.MipLevels = t->desc.MipLevels;
    }
    LOCK(dev);
    if (!t->drv) {                                   /* the driver's texture object: every level and face */
        t->drv = dev->drv->texture_create(dev->drv, t->cube ? PGL_TEX_CUBE : PGL_TEX_2D);
        for (int i = 0; i < t->nsub; i++) dev->drv->texture_set_image(dev->drv, t->drv, i / (int)t->desc.MipLevels, i % (int)t->desc.MipLevels, t->img[i]);
    }
    UNLOCK(dev);
    *out = (ID3D11ShaderResourceView *)v;
    return S_OK;
}
static HRESULT WINAPI dev_CreateRenderTargetView(ID3D11Device *iface, ID3D11Resource *res, const D3D11_RENDER_TARGET_VIEW_DESC *desc, ID3D11RenderTargetView **out)
{
    d3d11_tex2d *t = as_kind(res, K_TEX2D);
    if (!t || t->fi->depth || t->fi->block) return E_INVALIDARG;
    UINT mip = 0, slice = 0;
    if (desc) {
        if (desc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) mip = desc->Texture2D.MipSlice;
        else if (desc->ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY && desc->Texture2DArray.ArraySize == 1) { mip = desc->Texture2DArray.MipSlice; slice = desc->Texture2DArray.FirstArraySlice; }
        else return E_INVALIDARG;
    }
    if (mip >= t->desc.MipLevels || slice >= t->desc.ArraySize) return E_INVALIDARG;
    if (!out) return S_FALSE;
    d3d11_view *v = view_new(dev_of(iface), K_RTV, t);
    v->mip = (int)mip; v->slice = (int)slice;
    if (desc) v->desc.rtv = *desc; else { v->desc.rtv.Format = t->desc.Format; v->desc.rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; }
    *out = (ID3D11RenderTargetView *)v;
    return S_OK;
}
static HRESULT WINAPI dev_CreateDepthStencilView(ID3D11Device *iface, ID3D11Resource *res, const D3D11_DEPTH_STENCIL_VIEW_DESC *desc, ID3D11DepthStencilView **out)
{
    d3d11_tex2d *t = as_kind(res, K_TEX2D);
    if (!t || !t->fi->depth) return E_INVALIDARG;
    UINT mip = 0;
    if (desc) { if (desc->ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D) return E_INVALIDARG; mip = desc->Texture2D.MipSlice; }
    if (mip >= t->desc.MipLevels) return E_INVALIDARG;
    if (!out) return S_FALSE;
    d3d11_view *v = view_new(dev_of(iface), K_DSV, t);
    v->mip = (int)mip;
    if (desc) v->desc.dsv = *desc;
    else { v->desc.dsv.Format = t->desc.Format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT : t->desc.Format; v->desc.dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; }
    *out = (ID3D11DepthStencilView *)v;
    return S_OK;
}
static HRESULT WINAPI dev_CreateUnorderedAccessView(ID3D11Device *iface, ID3D11Resource *res, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, ID3D11UnorderedAccessView **out)
{ (void)iface; (void)res; (void)desc; if (out) *out = NULL; return E_NOTIMPL; }

/* ==== state objects ====================================================== */
static void WINAPI state_GetDesc(d3d11_state *s, void *d)
{
    if (!d) return;
    switch (s->o.kind) {
    case K_SAMPLER: memcpy(d, &s->desc.samp, sizeof s->desc.samp); break;
    case K_BLEND: memcpy(d, &s->desc.blend, sizeof s->desc.blend); break;
    case K_DEPTHSTENCIL: memcpy(d, &s->desc.ds, sizeof s->desc.ds); break;
    default: memcpy(d, &s->desc.rs, sizeof s->desc.rs); break;
    }
}
static void *const state_vtbl[] = { OBJ_METHODS, (void *)state_GetDesc };
static HRESULT state_create(ID3D11Device *iface, int kind, const void *desc, size_t size, void **out)
{
    if (!desc) return E_INVALIDARG;
    if (!out) return S_FALSE;
    d3d11_state *s = d3d11_obj_new(dev_of(iface), kind, sizeof *s, state_vtbl, NULL);
    memcpy(&s->desc, desc, size);
    *out = s;
    return S_OK;
}
static HRESULT WINAPI dev_CreateBlendState(ID3D11Device *i, const D3D11_BLEND_DESC *d, ID3D11BlendState **o) { return state_create(i, K_BLEND, d, sizeof *d, (void **)o); }
static HRESULT WINAPI dev_CreateDepthStencilState(ID3D11Device *i, const D3D11_DEPTH_STENCIL_DESC *d, ID3D11DepthStencilState **o) { return state_create(i, K_DEPTHSTENCIL, d, sizeof *d, (void **)o); }
static HRESULT WINAPI dev_CreateRasterizerState(ID3D11Device *i, const D3D11_RASTERIZER_DESC *d, ID3D11RasterizerState **o) { return state_create(i, K_RASTERIZER, d, sizeof *d, (void **)o); }
static HRESULT WINAPI dev_CreateSamplerState(ID3D11Device *i, const D3D11_SAMPLER_DESC *d, ID3D11SamplerState **o) { return state_create(i, K_SAMPLER, d, sizeof *d, (void **)o); }

/* ==== input layouts ====================================================== */
static void *const layout_vtbl[] = { OBJ_METHODS };
static HRESULT WINAPI dev_CreateInputLayout(ID3D11Device *iface, const D3D11_INPUT_ELEMENT_DESC *el, UINT n, const void *code, SIZE_T size, ID3D11InputLayout **out)
{
    (void)code; (void)size;                          /* elements are matched to the vertex shader's signature by semantic at draw time */
    if (n > 32 || (n && !el)) return E_INVALIDARG;
    if (!out) return S_FALSE;
    d3d11_layout *l = d3d11_obj_new(dev_of(iface), K_LAYOUT, sizeof *l, layout_vtbl, NULL);
    UINT next[D3D11_VB_SLOTS] = { 0 };
    for (UINT i = 0; i < n; i++) {
        l->el[i] = el[i];
        lstrcpynA(l->names[i], el[i].SemanticName ? el[i].SemanticName : "", sizeof l->names[i]);
        l->el[i].SemanticName = l->names[i];
        UINT slot = el[i].InputSlot < D3D11_VB_SLOTS ? el[i].InputSlot : 0;
        const d3d11_fmt *fi = d3d11_format(el[i].Format);
        UINT bytes = fi ? fi->bpp : (el[i].Format == DXGI_FORMAT_R32G32B32_FLOAT || el[i].Format == DXGI_FORMAT_R32G32B32_UINT || el[i].Format == DXGI_FORMAT_R32G32B32_SINT) ? 12 :
                     (el[i].Format >= DXGI_FORMAT_R32G32B32A32_TYPELESS && el[i].Format <= DXGI_FORMAT_R32G32B32A32_SINT) ? 16 :
                     (el[i].Format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && el[i].Format <= DXGI_FORMAT_R16G16B16A16_SINT) ? 8 :
                     (el[i].Format >= DXGI_FORMAT_R32G32_TYPELESS && el[i].Format <= DXGI_FORMAT_R32G32_SINT) ? 8 :
                     (el[i].Format >= DXGI_FORMAT_R8G8_TYPELESS && el[i].Format <= DXGI_FORMAT_R8G8_SINT) ? 2 :
                     (el[i].Format >= DXGI_FORMAT_R16_TYPELESS && el[i].Format <= DXGI_FORMAT_R16_SINT) ? 2 :
                     (el[i].Format >= DXGI_FORMAT_R8_TYPELESS && el[i].Format <= DXGI_FORMAT_R8_SINT) ? 1 : 4;
        if (el[i].AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT) l->el[i].AlignedByteOffset = (next[slot] + 3) & ~3u;
        next[slot] = l->el[i].AlignedByteOffset + bytes;
    }
    l->nel = n;
    *out = (ID3D11InputLayout *)l;
    return S_OK;
}

/* ==== shaders ============================================================ */
static void *const shader_vtbl[] = { OBJ_METHODS };
static void shader_destroy(d3d_obj *o)
{
    d3d11_shader *s = (d3d11_shader *)o;
    o->dev->drv->flush(o->dev->drv);
    d3d11_progs_flush(o->dev, s->id);
    dxbc_free(&s->tr);
}
static HRESULT shader_create(ID3D11Device *iface, int kind, const void *code, SIZE_T size, void **out)
{
    d3d11_device *dev = dev_of(iface);
    char err[160] = "";
    if (!code || size < 32) return E_INVALIDARG;
    int type = dxbc_type(code, size);
    if (type != (kind == K_VS ? DXBC_VERTEX : DXBC_PIXEL)) { d3d11_trace("d3d11: Create%sShader: the byte code is not a %s shader\n", kind == K_VS ? "Vertex" : "Pixel", kind == K_VS ? "vertex" : "pixel"); return E_INVALIDARG; }
    d3d11_shader *s = d3d11_obj_new(dev, kind, sizeof *s, shader_vtbl, shader_destroy);
    if (!dxbc_translate(code, size, 0, &s->tr, err, sizeof err)) {
        d3d11_trace("d3d11: shader not translated: %s\n", err);
        s->o.destroy = NULL;
        obj_Release(&s->o);
        return E_INVALIDARG;
    }
    s->id = ++dev->shader_ids;
    if (!out) { obj_Release(&s->o); return S_FALSE; }
    *out = s;
    return S_OK;
}
static HRESULT WINAPI dev_CreateVertexShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11VertexShader **out) { (void)cl; return shader_create(i, K_VS, code, size, (void **)out); }
static HRESULT WINAPI dev_CreatePixelShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11PixelShader **out) { (void)cl; return shader_create(i, K_PS, code, size, (void **)out); }
/* geometry, hull, domain and compute shaders: not implemented (README: the feature level 11_0 we claim is a subset) */
static HRESULT WINAPI dev_CreateGeometryShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11GeometryShader **out) { (void)i; (void)code; (void)size; (void)cl; if (out) *out = NULL; d3d11_trace("d3d11: geometry shaders are not implemented\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateGeometryShaderWithStreamOutput(ID3D11Device *i, const void *code, SIZE_T size, const D3D11_SO_DECLARATION_ENTRY *so, UINT nso, const UINT *strides, UINT nstrides, UINT rs, ID3D11ClassLinkage *cl, ID3D11GeometryShader **out)
{ (void)i; (void)code; (void)size; (void)so; (void)nso; (void)strides; (void)nstrides; (void)rs; (void)cl; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateHullShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11HullShader **out) { (void)i; (void)code; (void)size; (void)cl; if (out) *out = NULL; d3d11_trace("d3d11: hull shaders are not implemented\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateDomainShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11DomainShader **out) { (void)i; (void)code; (void)size; (void)cl; if (out) *out = NULL; d3d11_trace("d3d11: domain shaders are not implemented\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateComputeShader(ID3D11Device *i, const void *code, SIZE_T size, ID3D11ClassLinkage *cl, ID3D11ComputeShader **out) { (void)i; (void)code; (void)size; (void)cl; if (out) *out = NULL; d3d11_trace("d3d11: compute shaders are not implemented\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateClassLinkage(ID3D11Device *i, ID3D11ClassLinkage **out) { (void)i; if (out) *out = NULL; return E_NOTIMPL; }

/* ==== queries: they answer at once ======================================= */
static UINT WINAPI query_GetDataSize(d3d11_query *q)
{
    switch (q->desc.Query) {
    case D3D11_QUERY_EVENT: case D3D11_QUERY_OCCLUSION_PREDICATE: return sizeof(BOOL);
    case D3D11_QUERY_OCCLUSION: case D3D11_QUERY_TIMESTAMP: return sizeof(UINT64);
    case D3D11_QUERY_TIMESTAMP_DISJOINT: return sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT);
    case D3D11_QUERY_PIPELINE_STATISTICS: return sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS);
    default: return 0;
    }
}
static void WINAPI query_GetDesc(d3d11_query *q, D3D11_QUERY_DESC *d) { if (d) *d = q->desc; }
static void *const query_vtbl[] = { OBJ_METHODS, (void *)query_GetDataSize, (void *)query_GetDesc };
static HRESULT WINAPI dev_CreateQuery(ID3D11Device *iface, const D3D11_QUERY_DESC *desc, ID3D11Query **out)
{
    if (!desc || desc->Query > D3D11_QUERY_PIPELINE_STATISTICS) return E_INVALIDARG;
    if (!out) return S_FALSE;
    d3d11_query *q = d3d11_obj_new(dev_of(iface), K_QUERY, sizeof *q, query_vtbl, NULL);
    q->desc = *desc;
    *out = (ID3D11Query *)q;
    return S_OK;
}
static HRESULT WINAPI dev_CreatePredicate(ID3D11Device *i, const D3D11_QUERY_DESC *d, ID3D11Predicate **out) { (void)i; (void)d; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI dev_CreateCounter(ID3D11Device *i, const D3D11_COUNTER_DESC *d, ID3D11Counter **out) { (void)i; (void)d; if (out) *out = NULL; return E_NOTIMPL; }
/* deferred contexts: not implemented (one immediate context) */
static HRESULT WINAPI dev_CreateDeferredContext(ID3D11Device *i, UINT flags, ID3D11DeviceContext **out) { (void)i; (void)flags; if (out) *out = NULL; d3d11_trace("d3d11: deferred contexts are not implemented\n"); return E_NOTIMPL; }
static HRESULT WINAPI dev_OpenSharedResource(ID3D11Device *i, HANDLE h, REFIID iid, void **out) { (void)i; (void)h; (void)iid; if (out) *out = NULL; return E_NOTIMPL; }

/* ==== capabilities ======================================================= */
static HRESULT WINAPI dev_CheckFormatSupport(ID3D11Device *i, DXGI_FORMAT f, UINT *support)
{
    (void)i;
    if (!support) return E_INVALIDARG;
    *support = 0;
    /* vertex and index data */
    if (f == DXGI_FORMAT_R16_UINT || f == DXGI_FORMAT_R32_UINT) *support |= D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER | D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER | D3D11_FORMAT_SUPPORT_BUFFER;
    if ((f >= DXGI_FORMAT_R32G32B32A32_FLOAT && f <= DXGI_FORMAT_R32G32B32_SINT) || (f >= DXGI_FORMAT_R16G16B16A16_FLOAT && f <= DXGI_FORMAT_R32G32_SINT) ||
        (f >= DXGI_FORMAT_R10G10B10A2_UNORM && f <= DXGI_FORMAT_R16G16_SINT) || (f >= DXGI_FORMAT_R32_FLOAT && f <= DXGI_FORMAT_R32_SINT) || (f >= DXGI_FORMAT_R8G8_UNORM && f <= DXGI_FORMAT_R8_SINT) ||
        f == DXGI_FORMAT_B8G8R8A8_UNORM) *support |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER | D3D11_FORMAT_SUPPORT_BUFFER;
    const d3d11_fmt *fi = d3d11_format(f);
    if (fi) {
        *support |= D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
        if (fi->depth) *support |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON | D3D11_FORMAT_SUPPORT_SHADER_LOAD;
        else {
            *support |= D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_MIP;
            if (!fi->block) *support |= D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_BLENDABLE | D3D11_FORMAT_SUPPORT_MIP_AUTOGEN;
            if (fi->kind == FK_BGRA || fi->kind == FK_RGBA || fi->kind == FK_BGRX) *support |= D3D11_FORMAT_SUPPORT_DISPLAY;
        }
    }
    return *support ? S_OK : E_FAIL;
}
static HRESULT WINAPI dev_CheckMultisampleQualityLevels(ID3D11Device *i, DXGI_FORMAT f, UINT count, UINT *levels) { (void)i; if (!levels) return E_INVALIDARG; *levels = count == 1 && d3d11_format(f) ? 1 : 0; return S_OK; }
static void WINAPI dev_CheckCounterInfo(ID3D11Device *i, D3D11_COUNTER_INFO *ci) { (void)i; if (ci) memset(ci, 0, sizeof *ci); }
static HRESULT WINAPI dev_CheckCounter(ID3D11Device *i, const D3D11_COUNTER_DESC *d, D3D11_COUNTER_TYPE *t, UINT *n, char *name, UINT *nl, char *units, UINT *ul, char *descr, UINT *dl)
{ (void)i; (void)d; (void)t; (void)n; (void)name; (void)nl; (void)units; (void)ul; (void)descr; (void)dl; return E_NOTIMPL; }
static HRESULT WINAPI dev_CheckFeatureSupport(ID3D11Device *iface, D3D11_FEATURE feature, void *data, UINT size)
{
    if (!data) return E_INVALIDARG;
    switch (feature) {
    case D3D11_FEATURE_THREADING: if (size != sizeof(D3D11_FEATURE_DATA_THREADING)) return E_INVALIDARG; memset(data, 0, size); return S_OK;
    case D3D11_FEATURE_DOUBLES: if (size != sizeof(D3D11_FEATURE_DATA_DOUBLES)) return E_INVALIDARG; memset(data, 0, size); return S_OK;
    case D3D11_FEATURE_FORMAT_SUPPORT: {
        D3D11_FEATURE_DATA_FORMAT_SUPPORT *fs = data;
        if (size != sizeof *fs) return E_INVALIDARG;
        return dev_CheckFormatSupport(iface, fs->InFormat, &fs->OutFormatSupport);
    }
    case D3D11_FEATURE_FORMAT_SUPPORT2: { D3D11_FEATURE_DATA_FORMAT_SUPPORT2 *fs = data; if (size != sizeof *fs) return E_INVALIDARG; fs->OutFormatSupport2 = 0; return S_OK; }
    case D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS: if (size != sizeof(D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS)) return E_INVALIDARG; memset(data, 0, size); return S_OK;     /* no compute shaders */
    default: return E_INVALIDARG;
    }
}

/* ==== the device ========================================================= */
ULONG d3d11_dev_addref(d3d11_device *d) { return (ULONG)InterlockedIncrement(&d->ref); }
void d3d11_progs_flush(d3d11_device *dev, int shader_id)
{
    for (int i = 0; i < D3D11_PROG_CACHE; i++) {
        d3d11_prog *p = &dev->progs[i];
        if (!p->used || (shader_id && p->vs_id != shader_id && p->ps_id != shader_id)) continue;
        dev->drv->program_destroy(dev->drv, p->dp);
        glsl_program_free(p->gp);
        memset(p, 0, sizeof *p);
    }
}
ULONG d3d11_dev_release(d3d11_device *d)
{
    LONG r = InterlockedDecrement(&d->ref);
    if (r) return (ULONG)r;
    /* no reference to the device, its context or any of its objects is left: what the pipeline state still binds goes now */
    d->ref = 1 << 20;
    d->drv->flush(d->drv);
    d3d11_pipeline_release(d);
    d3d11_progs_flush(d, 0);
    d->drv->destroy(d->drv);
    if (d->adapter) IUnknown_Release(d->adapter);
    free(d->attr_buf); free(d->idx_buf); free(d->uniforms);
    DeleteCriticalSection(&d->lock);
    free(d);
    return 0;
}
static HRESULT WINAPI dev_QueryInterface(ID3D11Device *iface, REFIID iid, void **out)
{
    d3d11_device *d = dev_of(iface);
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D11Device)) { d3d11_dev_addref(d); *out = iface; return S_OK; }
    if (IsEqualGUID(iid, &IID_IDXGIDevice) || IsEqualGUID(iid, &IID_IDXGIDevice1) || IsEqualGUID(iid, &IID_IDXGIObject)) { d3d11_dev_addref(d); *out = &d->dxgi; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI dev_AddRef(ID3D11Device *iface) { return d3d11_dev_addref(dev_of(iface)); }
static ULONG WINAPI dev_Release(ID3D11Device *iface) { return d3d11_dev_release(dev_of(iface)); }
static HRESULT WINAPI dev_GetPrivateData(ID3D11Device *i, REFGUID g, UINT *size, void *data) { (void)i; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI dev_SetPrivateData(ID3D11Device *i, REFGUID g, UINT size, const void *data) { (void)i; (void)g; (void)size; (void)data; return S_OK; }
static HRESULT WINAPI dev_SetPrivateDataInterface(ID3D11Device *i, REFGUID g, const IUnknown *u) { (void)i; (void)g; (void)u; return S_OK; }
static D3D_FEATURE_LEVEL WINAPI dev_GetFeatureLevel(ID3D11Device *i) { return dev_of(i)->level; }
static UINT WINAPI dev_GetCreationFlags(ID3D11Device *i) { return dev_of(i)->flags; }
static HRESULT WINAPI dev_GetDeviceRemovedReason(ID3D11Device *i) { (void)i; return S_OK; }
static void WINAPI dev_GetImmediateContext(ID3D11Device *i, ID3D11DeviceContext **out) { if (out) { d3d11_dev_addref(dev_of(i)); *out = (ID3D11DeviceContext *)&dev_of(i)->ctx; } }
static HRESULT WINAPI dev_SetExceptionMode(ID3D11Device *i, UINT flags) { (void)i; (void)flags; return S_OK; }
static UINT WINAPI dev_GetExceptionMode(ID3D11Device *i) { (void)i; return 0; }

void d3d11_init_device_vtbl(ID3D11DeviceVtbl *v)
{
    #define M(n) v->n = dev_##n
    M(QueryInterface); M(AddRef); M(Release); M(CreateBuffer); M(CreateTexture1D); M(CreateTexture2D); M(CreateTexture3D); M(CreateShaderResourceView);
    M(CreateUnorderedAccessView); M(CreateRenderTargetView); M(CreateDepthStencilView); M(CreateInputLayout); M(CreateVertexShader); M(CreateGeometryShader);
    M(CreateGeometryShaderWithStreamOutput); M(CreatePixelShader); M(CreateHullShader); M(CreateDomainShader); M(CreateComputeShader); M(CreateClassLinkage);
    M(CreateBlendState); M(CreateDepthStencilState); M(CreateRasterizerState); M(CreateSamplerState); M(CreateQuery); M(CreatePredicate); M(CreateCounter);
    M(CreateDeferredContext); M(OpenSharedResource); M(CheckFormatSupport); M(CheckMultisampleQualityLevels); M(CheckCounterInfo); M(CheckCounter);
    M(CheckFeatureSupport); M(GetPrivateData); M(SetPrivateData); M(SetPrivateDataInterface); M(GetFeatureLevel); M(GetCreationFlags); M(GetDeviceRemovedReason);
    M(GetImmediateContext); M(SetExceptionMode); M(GetExceptionMode);
    #undef M
}

static ID3D11DeviceVtbl device_vtbl;
static ID3D11DeviceContextVtbl context_vtbl;
static LONG vtbl_ready;
HRESULT d3d11_device_create(IUnknown *adapter, UINT flags, D3D_FEATURE_LEVEL level, d3d11_device **out)
{
    if (!InterlockedExchange(&vtbl_ready, 1)) { d3d11_init_device_vtbl(&device_vtbl); d3d11_init_context_vtbl(&context_vtbl); }
    d3d11_device *d = pgl_zalloc(sizeof *d);
    d->vtbl = &device_vtbl; d->ctx.vtbl = &context_vtbl; d->ctx.dev = d; d->dxgi.vtbl = dxgi_device_vtbl; d->dxgi.dev = d;
    d->ref = 1; d->level = level; d->flags = flags;
    d->drv = pgl_driver_create();
    if (!d->drv) { free(d); return E_OUTOFMEMORY; }
    InitializeCriticalSection(&d->lock);
    d->adapter = adapter;
    if (adapter) IUnknown_AddRef(adapter);
    d->st.topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    d->st.blend_factor[0] = d->st.blend_factor[1] = d->st.blend_factor[2] = d->st.blend_factor[3] = 1.0f; d->st.sample_mask = 0xFFFFFFFFu;
    *out = d;
    return S_OK;
}
