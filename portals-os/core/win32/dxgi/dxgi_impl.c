/*
 * dxgi_impl.c - the DXGI objects of Portals: IDXGIFactory1, one
 * IDXGIAdapter1 (the pipeline behind win32/opengl/src/drv.h: today the
 * software rasteriser), one IDXGIOutput (the display Portals Core runs
 * on), IDXGISwapChain, and the IDXGIDevice1 face of a Direct3D 11 device.
 *
 * Built into d3d11.dll (the swap chain's back buffer is a texture of the
 * device and uses its driver); dxgi.dll's CreateDXGIFactory* forward here
 * (dxgi_dll.c).
 *
 * A swap chain owns a "window chain" (win32/opengl/src/winchain.h): on
 * Portals its buffers are shared with the compositor and Present flips,
 * nothing is copied; with DXGI_SWAP_EFFECT_SEQUENTIAL, or when the back
 * buffer and the window's client area differ in size (it is stretched
 * then), the frame is copied. The sync interval paces presents to
 * multiples of 1/60 s (the compositor's rate; there is no real vertical
 * blank to wait for yet). Fullscreen is a borderless window covering the
 * screen; ResizeTarget changes the display mode with ChangeDisplaySettings
 * when the swap chain is fullscreen.
 */
#include "../d3d11/d3d11_priv.h"

typedef struct dxgi_obj { void *const *vtbl; LONG ref; IUnknown *parent; } dxgi_obj;      /* factory, adapter, output */
static void *const factory_vtbl[], *const adapter_vtbl[], *const output_vtbl[], *const swapchain_vtbl[];

/* ==== IDXGIObject of factory / adapter / output ========================== */
static ULONG WINAPI o_AddRef(dxgi_obj *o) { return (ULONG)InterlockedIncrement(&o->ref); }
static ULONG WINAPI o_Release(dxgi_obj *o)
{
    LONG r = InterlockedDecrement(&o->ref);
    if (!r) { if (o->parent) IUnknown_Release(o->parent); free(o); }
    return (ULONG)r;
}
static HRESULT WINAPI o_QueryInterface(dxgi_obj *o, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    int ok = IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDXGIObject);
    if (o->vtbl == factory_vtbl) ok |= IsEqualGUID(iid, &IID_IDXGIFactory) || IsEqualGUID(iid, &IID_IDXGIFactory1);
    else if (o->vtbl == adapter_vtbl) ok |= IsEqualGUID(iid, &IID_IDXGIAdapter) || IsEqualGUID(iid, &IID_IDXGIAdapter1);
    else ok |= IsEqualGUID(iid, &IID_IDXGIOutput);
    if (!ok) { *out = NULL; return E_NOINTERFACE; }
    o_AddRef(o);
    *out = o;
    return S_OK;
}
static HRESULT WINAPI o_SetPrivateData(dxgi_obj *o, REFGUID g, UINT size, const void *data) { (void)o; (void)g; (void)size; (void)data; return S_OK; }
static HRESULT WINAPI o_SetPrivateDataInterface(dxgi_obj *o, REFGUID g, const IUnknown *u) { (void)o; (void)g; (void)u; return S_OK; }
static HRESULT WINAPI o_GetPrivateData(dxgi_obj *o, REFGUID g, UINT *size, void *data) { (void)o; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI o_GetParent(dxgi_obj *o, REFIID iid, void **out) { if (!out) return E_POINTER; if (!o->parent) { *out = NULL; return E_NOINTERFACE; } return IUnknown_QueryInterface(o->parent, iid, out); }
#define O_METHODS (void *)o_QueryInterface, (void *)o_AddRef, (void *)o_Release, (void *)o_SetPrivateData, (void *)o_SetPrivateDataInterface, (void *)o_GetPrivateData, (void *)o_GetParent
static dxgi_obj *o_new(void *const *vtbl, IUnknown *parent)
{
    dxgi_obj *o = pgl_zalloc(sizeof *o);
    o->vtbl = vtbl; o->ref = 1; o->parent = parent;
    if (parent) IUnknown_AddRef(parent);
    return o;
}
static HRESULT WINAPI stub_notimpl(void) { return E_NOTIMPL; }

/* ==== the output ========================================================= */
static void screen_size(UINT *w, UINT *h) { *w = (UINT)GetSystemMetrics(SM_CXSCREEN); *h = (UINT)GetSystemMetrics(SM_CYSCREEN); if (!*w || !*h) { *w = 1024; *h = 768; } }
static UINT mode_list(DXGI_FORMAT f, DXGI_MODE_DESC *out)
{
    static const UINT sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 1024 }, { 1600, 900 }, { 1920, 1080 } };
    UINT sw, sh, n = 0;
    const d3d11_fmt *fi = d3d11_format(f);
    if (!fi || (fi->kind != FK_BGRA && fi->kind != FK_RGBA && fi->kind != FK_BGRX)) return 0;
    screen_size(&sw, &sh);
    for (size_t i = 0; i <= PGL_COUNT(sizes); i++) {
        UINT w = i < PGL_COUNT(sizes) ? sizes[i][0] : sw, h = i < PGL_COUNT(sizes) ? sizes[i][1] : sh;
        if (i < PGL_COUNT(sizes) && (w > sw || h > sh || (w == sw && h == sh))) continue;
        if (out) { memset(&out[n], 0, sizeof out[n]); out[n].Width = w; out[n].Height = h; out[n].RefreshRate.Numerator = 60; out[n].RefreshRate.Denominator = 1; out[n].Format = f; }
        n++;
    }
    return n;
}
static HRESULT WINAPI out_GetDesc(dxgi_obj *o, DXGI_OUTPUT_DESC *d)
{
    (void)o;
    if (!d) return E_INVALIDARG;
    UINT w, h;
    screen_size(&w, &h);
    memset(d, 0, sizeof *d);
    lstrcpyW(d->DeviceName, L"\\\\.\\DISPLAY1");
    d->DesktopCoordinates.right = (LONG)w; d->DesktopCoordinates.bottom = (LONG)h; d->AttachedToDesktop = TRUE; d->Rotation = DXGI_MODE_ROTATION_IDENTITY;
    POINT pt = { 0, 0 };
    d->Monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    return S_OK;
}
static HRESULT WINAPI out_GetDisplayModeList(dxgi_obj *o, DXGI_FORMAT f, UINT flags, UINT *n, DXGI_MODE_DESC *modes)
{
    (void)o; (void)flags;
    if (!n) return E_INVALIDARG;
    UINT have = mode_list(f, NULL);
    if (!modes) { *n = have; return S_OK; }
    if (*n < have) return DXGI_ERROR_MORE_DATA;
    *n = mode_list(f, modes);
    return S_OK;
}
static HRESULT WINAPI out_FindClosestMatchingMode(dxgi_obj *o, const DXGI_MODE_DESC *want, DXGI_MODE_DESC *best, IUnknown *dev)
{
    (void)o; (void)dev;
    if (!want || !best) return E_INVALIDARG;
    DXGI_MODE_DESC list[16];
    DXGI_FORMAT f = want->Format ? want->Format : DXGI_FORMAT_B8G8R8A8_UNORM;
    UINT n = mode_list(f, list), pick = n ? n - 1 : 0;
    if (!n) return DXGI_ERROR_NOT_FOUND;
    u64 bd = ~0ull;
    if (want->Width && want->Height) for (UINT i = 0; i < n; i++) {
        s64 dw = (s64)list[i].Width - want->Width, dh = (s64)list[i].Height - want->Height;
        u64 d = (u64)(dw * dw + dh * dh);
        if (d < bd) { bd = d; pick = i; }
    }
    *best = list[pick];
    return S_OK;
}
static HRESULT WINAPI out_WaitForVBlank(dxgi_obj *o) { (void)o; Sleep(16); return S_OK; }      /* no vertical blank interrupt yet: one frame of the compositor */
static HRESULT WINAPI out_ok(void) { return S_OK; }
static void *const output_vtbl[] = { O_METHODS, (void *)out_GetDesc, (void *)out_GetDisplayModeList, (void *)out_FindClosestMatchingMode, (void *)out_WaitForVBlank,
    (void *)out_ok /* TakeOwnership */, (void *)out_ok /* ReleaseOwnership */, (void *)stub_notimpl, (void *)stub_notimpl, (void *)stub_notimpl, (void *)stub_notimpl, (void *)stub_notimpl, (void *)stub_notimpl };

/* ==== the adapter ======================================================== */
static HRESULT WINAPI ad_EnumOutputs(dxgi_obj *a, UINT i, IDXGIOutput **out)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (i != 0) return DXGI_ERROR_NOT_FOUND;
    *out = (IDXGIOutput *)o_new(output_vtbl, (IUnknown *)a);
    return S_OK;
}
static HRESULT WINAPI ad_GetDesc1(dxgi_obj *a, DXGI_ADAPTER_DESC1 *d)
{
    (void)a;
    if (!d) return E_INVALIDARG;
    memset(d, 0, sizeof *d);
    lstrcpyW(d->Description, L"Portals software rasteriser (Direct3D 11)");
    d->VendorId = 0x504F; d->DeviceId = 0x0011; d->SharedSystemMemory = 256u << 20; d->AdapterLuid.LowPart = 0x11D3D; d->Flags = DXGI_ADAPTER_FLAG_SOFTWARE;
    return S_OK;
}
static HRESULT WINAPI ad_GetDesc(dxgi_obj *a, DXGI_ADAPTER_DESC *d)
{
    DXGI_ADAPTER_DESC1 d1;
    if (!d) return E_INVALIDARG;
    ad_GetDesc1(a, &d1);
    memcpy(d, &d1, sizeof *d);
    return S_OK;
}
static HRESULT WINAPI ad_CheckInterfaceSupport(dxgi_obj *a, REFGUID g, LARGE_INTEGER *ver)
{
    (void)a;
    if (ver) ver->QuadPart = 0x000B000000000001ll;
    return IsEqualGUID(g, &IID_ID3D11Device) || IsEqualGUID(g, &IID_IDXGIDevice) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}
static void *const adapter_vtbl[] = { O_METHODS, (void *)ad_EnumOutputs, (void *)ad_GetDesc, (void *)ad_CheckInterfaceSupport, (void *)ad_GetDesc1 };

/* ==== the factory ======================================================== */
static HRESULT WINAPI fa_EnumAdapters(dxgi_obj *f, UINT i, IDXGIAdapter **out)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (i != 0) return DXGI_ERROR_NOT_FOUND;
    *out = (IDXGIAdapter *)o_new(adapter_vtbl, (IUnknown *)f);
    return S_OK;
}
static HRESULT WINAPI fa_MakeWindowAssociation(dxgi_obj *f, HWND w, UINT flags) { (void)f; (void)w; (void)flags; return S_OK; }      /* no Alt+Enter handling to turn off */
static HRESULT WINAPI fa_GetWindowAssociation(dxgi_obj *f, HWND *w) { (void)f; if (!w) return E_INVALIDARG; *w = NULL; return S_OK; }
static HRESULT WINAPI fa_CreateSwapChain(dxgi_obj *f, IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out)
{
    ID3D11Device *d3d = NULL;
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!device || !desc) return DXGI_ERROR_INVALID_CALL;
    if (FAILED(IUnknown_QueryInterface(device, &IID_ID3D11Device, (void **)&d3d)) || !d3d) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = d3d->lpVtbl == ((d3d11_device *)d3d)->vtbl && ((d3d11_device *)d3d)->ctx.dev == (d3d11_device *)d3d ? dxgi_swapchain_create((IUnknown *)f, (d3d11_device *)d3d, desc, out) : DXGI_ERROR_INVALID_CALL;
    ID3D11Device_Release(d3d);
    return hr;
}
static HRESULT WINAPI fa_CreateSoftwareAdapter(dxgi_obj *f, HMODULE m, IDXGIAdapter **out) { (void)f; (void)m; if (out) *out = NULL; return E_NOTIMPL; }
static WINBOOL WINAPI fa_IsCurrent(dxgi_obj *f) { (void)f; return TRUE; }
static void *const factory_vtbl[] = { O_METHODS, (void *)fa_EnumAdapters, (void *)fa_MakeWindowAssociation, (void *)fa_GetWindowAssociation, (void *)fa_CreateSwapChain,
    (void *)fa_CreateSoftwareAdapter, (void *)fa_EnumAdapters /* EnumAdapters1 */, (void *)fa_IsCurrent };

HRESULT dxgi_factory_create(REFIID iid, void **out)
{
    if (!out) return E_INVALIDARG;
    dxgi_obj *f = o_new(factory_vtbl, NULL);
    HRESULT hr = o_QueryInterface(f, iid, out);
    o_Release(f);
    return hr;
}
HRESULT dxgi_default_adapter(IUnknown **out)
{
    dxgi_obj *f = o_new(factory_vtbl, NULL);
    *out = (IUnknown *)o_new(adapter_vtbl, (IUnknown *)f);
    o_Release(f);
    return S_OK;
}

/* ==== IDXGIDevice1 of a Direct3D 11 device =============================== */
#define DDEV(i) (((dxgi_device_iface *)(i))->dev)
static HRESULT WINAPI dd_QueryInterface(void *i, REFIID iid, void **out) { return ID3D11Device_QueryInterface((ID3D11Device *)DDEV(i), iid, out); }
static ULONG WINAPI dd_AddRef(void *i) { return d3d11_dev_addref(DDEV(i)); }
static ULONG WINAPI dd_Release(void *i) { return d3d11_dev_release(DDEV(i)); }
static HRESULT WINAPI dd_SetPrivateData(void *i, REFGUID g, UINT size, const void *data) { (void)i; (void)g; (void)size; (void)data; return S_OK; }
static HRESULT WINAPI dd_SetPrivateDataInterface(void *i, REFGUID g, const IUnknown *u) { (void)i; (void)g; (void)u; return S_OK; }
static HRESULT WINAPI dd_GetPrivateData(void *i, REFGUID g, UINT *size, void *data) { (void)i; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI dd_GetParent(void *i, REFIID iid, void **out) { if (!out) return E_POINTER; return IUnknown_QueryInterface(DDEV(i)->adapter, iid, out); }
static HRESULT WINAPI dd_GetAdapter(void *i, IDXGIAdapter **out) { if (!out) return E_INVALIDARG; return IUnknown_QueryInterface(DDEV(i)->adapter, &IID_IDXGIAdapter, (void **)out); }
static HRESULT WINAPI dd_CreateSurface(void *i, const DXGI_SURFACE_DESC *d, UINT n, DXGI_USAGE u, const DXGI_SHARED_RESOURCE *s, IDXGISurface **out) { (void)i; (void)d; (void)n; (void)u; (void)s; if (out) *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI dd_QueryResourceResidency(void *i, IUnknown *const *res, DXGI_RESIDENCY *st, UINT n) { (void)i; (void)res; if (st) for (UINT k = 0; k < n; k++) st[k] = DXGI_RESIDENCY_FULLY_RESIDENT; return S_OK; }
static HRESULT WINAPI dd_SetGPUThreadPriority(void *i, INT p) { (void)i; (void)p; return S_OK; }
static HRESULT WINAPI dd_GetGPUThreadPriority(void *i, INT *p) { (void)i; if (p) *p = 0; return S_OK; }
static HRESULT WINAPI dd_SetMaximumFrameLatency(void *i, UINT n) { (void)i; (void)n; return S_OK; }
static HRESULT WINAPI dd_GetMaximumFrameLatency(void *i, UINT *n) { (void)i; if (n) *n = 1; return S_OK; }
void *const dxgi_device_vtbl[] = { (void *)dd_QueryInterface, (void *)dd_AddRef, (void *)dd_Release, (void *)dd_SetPrivateData, (void *)dd_SetPrivateDataInterface, (void *)dd_GetPrivateData,
    (void *)dd_GetParent, (void *)dd_GetAdapter, (void *)dd_CreateSurface, (void *)dd_QueryResourceResidency, (void *)dd_SetGPUThreadPriority, (void *)dd_GetGPUThreadPriority,
    (void *)dd_SetMaximumFrameLatency, (void *)dd_GetMaximumFrameLatency };

/* ==== the swap chain ===================================================== */
typedef struct dxgi_swapchain {
    void *const *vtbl;
    LONG ref;
    IUnknown *factory;
    d3d11_device *dev;
    DXGI_SWAP_CHAIN_DESC desc;
    pgl_winchain chain;
    d3d11_tex2d *back;
    u64 last_present_us; UINT presents;
    int fullscreen, mode_changed; LONG saved_style; RECT saved_rect;
} dxgi_swapchain;

static void sc_drop_buffers(dxgi_swapchain *sc)
{
    d3d11_device *dev = sc->dev;
    LOCK(dev);
    dev->drv->flush(dev->drv);
    UNLOCK(dev);
    if (sc->back) {
        d3d11_tex2d *t = sc->back;
        if (t->o.ref > 1 || t->o.bind) {             /* the program still holds the texture or a view of it: it gets pixels of its own (undefined contents) */
            LOCK(dev);
            drv_image *own = dev->drv->image_create(dev->drv, (int)t->desc.Width, (int)t->desc.Height, PGL_FMT_BGRA8);
            if (own) { t->img[0] = own; t->img_borrowed = 0; if (t->drv) dev->drv->texture_set_image(dev->drv, t->drv, 0, 0, own); }
            UNLOCK(dev);
        }
        ((ULONG (WINAPI *)(void *))t->o.vtbl[2])(t);
        sc->back = NULL;
    }
    LOCK(dev);
    winchain_destroy(dev->drv, &sc->chain);
    UNLOCK(dev);
}
static HRESULT sc_make_buffers(dxgi_swapchain *sc)
{
    d3d11_device *dev = sc->dev;
    DXGI_SWAP_CHAIN_DESC *d = &sc->desc;
    HWND hwnd = d->OutputWindow;
    if (!d->BufferDesc.Width || !d->BufferDesc.Height) {
        RECT rc = { 0, 0, 0, 0 };
        if (hwnd) GetClientRect(hwnd, &rc);
        if (!d->BufferDesc.Width) d->BufferDesc.Width = rc.right > 0 ? (UINT)rc.right : 8;
        if (!d->BufferDesc.Height) d->BufferDesc.Height = rc.bottom > 0 ? (UINT)rc.bottom : 8;
    }
    LOCK(dev);
    int ok = winchain_create(dev->drv, &sc->chain, hwnd && IsWindow(hwnd) ? hwnd : NULL, (int)d->BufferDesc.Width, (int)d->BufferDesc.Height);
    UNLOCK(dev);
    if (!ok) return E_OUTOFMEMORY;
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = d->BufferDesc.Width; td.Height = d->BufferDesc.Height; td.MipLevels = 1; td.ArraySize = 1; td.Format = d->BufferDesc.Format; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | ((d->BufferUsage & DXGI_USAGE_SHADER_INPUT) ? D3D11_BIND_SHADER_RESOURCE : 0);
    HRESULT hr = d3d11_tex2d_create(dev, &td, NULL, &sc->chain, &sc->back);
    if (FAILED(hr)) { LOCK(dev); winchain_destroy(dev->drv, &sc->chain); UNLOCK(dev); }
    return hr;
}
static void sc_set_fullscreen(dxgi_swapchain *sc, int on)
{
    HWND hwnd = sc->desc.OutputWindow;
    if (!hwnd || !IsWindow(hwnd) || on == sc->fullscreen) return;
    if (on) {
        sc->saved_style = GetWindowLongA(hwnd, GWL_STYLE); GetWindowRect(hwnd, &sc->saved_rect);
        SetWindowLongA(hwnd, GWL_STYLE, (LONG)(WS_POPUP | WS_VISIBLE));
        SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        if (sc->mode_changed) { ChangeDisplaySettingsA(NULL, 0); sc->mode_changed = 0; }
        SetWindowLongA(hwnd, GWL_STYLE, sc->saved_style);
        SetWindowPos(hwnd, NULL, sc->saved_rect.left, sc->saved_rect.top, sc->saved_rect.right - sc->saved_rect.left, sc->saved_rect.bottom - sc->saved_rect.top, SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    sc->fullscreen = on; sc->desc.Windowed = !on;
}

static HRESULT WINAPI sc_QueryInterface(dxgi_swapchain *sc, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDXGIObject) || IsEqualGUID(iid, &IID_IDXGIDeviceSubObject) || IsEqualGUID(iid, &IID_IDXGISwapChain)) { InterlockedIncrement(&sc->ref); *out = sc; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI sc_AddRef(dxgi_swapchain *sc) { return (ULONG)InterlockedIncrement(&sc->ref); }
static ULONG WINAPI sc_Release(dxgi_swapchain *sc)
{
    LONG r = InterlockedDecrement(&sc->ref);
    if (!r) {
        d3d11_device *dev = sc->dev;
        sc_set_fullscreen(sc, 0);
        sc_drop_buffers(sc);
        IUnknown_Release(sc->factory);
        free(sc);
        d3d11_dev_release(dev);
    }
    return (ULONG)r;
}
static HRESULT WINAPI sc_GetParent(dxgi_swapchain *sc, REFIID iid, void **out) { return IUnknown_QueryInterface(sc->factory, iid, out); }
static HRESULT WINAPI sc_GetDevice(dxgi_swapchain *sc, REFIID iid, void **out) { return ID3D11Device_QueryInterface((ID3D11Device *)sc->dev, iid, out); }
static HRESULT WINAPI sc_Present(dxgi_swapchain *sc, UINT interval, UINT flags)
{
    d3d11_device *dev = sc->dev;
    HWND hwnd = sc->desc.OutputWindow;
    if (flags & DXGI_PRESENT_TEST) return S_OK;
    if (!sc->back) return DXGI_ERROR_INVALID_CALL;
    LOCK(dev);
    if (hwnd && IsWindow(hwnd)) {
        RECT d;
        GetClientRect(hwnd, &d);
        int same = d.right == (LONG)sc->desc.BufferDesc.Width && d.bottom == (LONG)sc->desc.BufferDesc.Height;
        /* DISCARD and the FLIP effects leave the back buffer undefined after a present: the buffers are exchanged */
        if (winchain_present(dev->drv, &sc->chain, NULL, NULL, NULL, same ? NULL : &d, 0, sc->desc.SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL)) sc->back->img[0] = winchain_back(&sc->chain);
    } else dev->drv->flush(dev->drv);
    sc->presents++; dev->frames++;
    UNLOCK(dev);
    u64 now = plat_usec();
    if (interval && sc->last_present_us) {
        u64 target = sc->last_present_us + (u64)PGL_MIN(interval, 4u) * 16667u;
        if (now < target && target - now < 200000u) { Sleep((DWORD)((target - now + 999u) / 1000u)); now = plat_usec(); }
    }
    sc->last_present_us = now;
    return S_OK;
}
static HRESULT WINAPI sc_GetBuffer(dxgi_swapchain *sc, UINT i, REFIID iid, void **out)
{
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (i != 0 || !sc->back) return DXGI_ERROR_INVALID_CALL;
    return ((HRESULT (WINAPI *)(void *, REFIID, void **))sc->back->o.vtbl[0])(sc->back, iid, out);
}
static HRESULT WINAPI sc_SetFullscreenState(dxgi_swapchain *sc, WINBOOL on, IDXGIOutput *target) { (void)target; sc_set_fullscreen(sc, on != 0); return S_OK; }
static HRESULT WINAPI sc_GetFullscreenState(dxgi_swapchain *sc, WINBOOL *on, IDXGIOutput **target) { if (on) *on = sc->fullscreen; if (target) *target = NULL; return S_OK; }
static HRESULT WINAPI sc_GetDesc(dxgi_swapchain *sc, DXGI_SWAP_CHAIN_DESC *d) { if (!d) return E_INVALIDARG; *d = sc->desc; return S_OK; }
static HRESULT WINAPI sc_ResizeBuffers(dxgi_swapchain *sc, UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags)
{
    (void)flags;
    /* as on Windows the program has released its views of the back buffer; ones it still holds keep the old texture alive but not its pixels */
    if (f != DXGI_FORMAT_UNKNOWN) { const d3d11_fmt *fi = d3d11_format(f); if (!fi || fi->depth || fi->block) return E_INVALIDARG; sc->desc.BufferDesc.Format = f; }
    if (sc->back && (sc->back->o.bind || sc->back->o.ref > 1)) return DXGI_ERROR_INVALID_CALL;       /* the program still holds the back buffer or a view of it */
    if (count) sc->desc.BufferCount = count;
    sc_drop_buffers(sc);
    sc->desc.BufferDesc.Width = w; sc->desc.BufferDesc.Height = h;
    return sc_make_buffers(sc);
}
static HRESULT WINAPI sc_ResizeTarget(dxgi_swapchain *sc, const DXGI_MODE_DESC *m)
{
    HWND hwnd = sc->desc.OutputWindow;
    if (!m || !hwnd) return DXGI_ERROR_INVALID_CALL;
    if (sc->fullscreen) {                            /* the display mode */
        DEVMODEA dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm; dm.dmPelsWidth = m->Width; dm.dmPelsHeight = m->Height; dm.dmBitsPerPel = 32; dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        if (ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN) != DISP_CHANGE_SUCCESSFUL) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        sc->mode_changed = 1;
        SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED);
        return S_OK;
    }
    RECT r = { 0, 0, (LONG)m->Width, (LONG)m->Height };
    AdjustWindowRectEx(&r, (DWORD)GetWindowLongA(hwnd, GWL_STYLE), FALSE, (DWORD)GetWindowLongA(hwnd, GWL_EXSTYLE));
    SetWindowPos(hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    return S_OK;
}
static HRESULT WINAPI sc_GetContainingOutput(dxgi_swapchain *sc, IDXGIOutput **out)
{
    IDXGIAdapter *a = NULL;
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (FAILED(IUnknown_QueryInterface(sc->dev->adapter, &IID_IDXGIAdapter, (void **)&a))) return DXGI_ERROR_INVALID_CALL;
    HRESULT hr = IDXGIAdapter_EnumOutputs(a, 0, out);
    IDXGIAdapter_Release(a);
    return hr;
}
static HRESULT WINAPI sc_GetFrameStatistics(dxgi_swapchain *sc, DXGI_FRAME_STATISTICS *s) { if (!s) return E_INVALIDARG; memset(s, 0, sizeof *s); s->PresentCount = sc->presents; s->PresentRefreshCount = sc->presents; return S_OK; }
static HRESULT WINAPI sc_GetLastPresentCount(dxgi_swapchain *sc, UINT *n) { if (!n) return E_INVALIDARG; *n = sc->presents; return S_OK; }
static void *const swapchain_vtbl[] = { (void *)sc_QueryInterface, (void *)sc_AddRef, (void *)sc_Release, (void *)o_SetPrivateData, (void *)o_SetPrivateDataInterface, (void *)o_GetPrivateData,
    (void *)sc_GetParent, (void *)sc_GetDevice, (void *)sc_Present, (void *)sc_GetBuffer, (void *)sc_SetFullscreenState, (void *)sc_GetFullscreenState, (void *)sc_GetDesc,
    (void *)sc_ResizeBuffers, (void *)sc_ResizeTarget, (void *)sc_GetContainingOutput, (void *)sc_GetFrameStatistics, (void *)sc_GetLastPresentCount };

HRESULT dxgi_swapchain_create(IUnknown *factory, d3d11_device *dev, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out)
{
    const d3d11_fmt *fi = d3d11_format(desc->BufferDesc.Format);
    if (!fi || fi->depth || fi->block) return DXGI_ERROR_INVALID_CALL;
    if (desc->SampleDesc.Count > 1) return DXGI_ERROR_INVALID_CALL;       /* no multisampling */
    dxgi_swapchain *sc = pgl_zalloc(sizeof *sc);
    sc->vtbl = swapchain_vtbl; sc->ref = 1; sc->dev = dev; sc->desc = *desc; sc->desc.SampleDesc.Count = 1; sc->desc.SampleDesc.Quality = 0;
    if (!sc->desc.BufferCount) sc->desc.BufferCount = 1;
    HRESULT hr = sc_make_buffers(sc);
    if (FAILED(hr)) { free(sc); return hr; }
    desc->BufferDesc.Width = sc->desc.BufferDesc.Width; desc->BufferDesc.Height = sc->desc.BufferDesc.Height;
    sc->factory = factory; IUnknown_AddRef(factory);
    d3d11_dev_addref(dev);
    if (!desc->Windowed) { sc->desc.Windowed = TRUE; sc_set_fullscreen(sc, 1); }
    *out = (IDXGISwapChain *)sc;
    return S_OK;
}
