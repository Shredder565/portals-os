/*
 * d3d11_main.c - d3d11.dll's entry points: D3D11CreateDevice and
 * D3D11CreateDeviceAndSwapChain. One adapter (the pipeline behind
 * win32/opengl/src/drv.h). Feature levels 9_1 - 11_0 are accepted; what
 * 11_0 means here is the subset in README.md (no geometry / tessellation /
 * compute stages).
 */
#include "d3d11_priv.h"

HRESULT WINAPI PortalsCreateDXGIFactory(REFIID iid, void **out) { return dxgi_factory_create(iid, out); }

HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter *adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT nlevels, UINT sdk,
                                 ID3D11Device **out_dev, D3D_FEATURE_LEVEL *out_level, ID3D11DeviceContext **out_ctx)
{
    (void)software; (void)sdk;
    if (out_dev) *out_dev = NULL;
    if (out_ctx) *out_ctx = NULL;
    if (adapter && type != D3D_DRIVER_TYPE_UNKNOWN) return E_INVALIDARG;
    if (type == D3D_DRIVER_TYPE_SOFTWARE) return E_INVALIDARG;            /* a software rasteriser DLL of the caller's */
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    if (levels && nlevels) {                         /* the first one in the caller's order that we have */
        UINT k;
        for (k = 0; k < nlevels; k++) if (levels[k] <= D3D_FEATURE_LEVEL_11_0 && levels[k] >= D3D_FEATURE_LEVEL_9_1) break;
        if (k == nlevels) return DXGI_ERROR_UNSUPPORTED;
        level = levels[k];
    }
    if (out_level) *out_level = level;
    if (!out_dev && !out_ctx) return S_FALSE;        /* "would it work": yes */
    IUnknown *ad = (IUnknown *)adapter;
    if (ad) IUnknown_AddRef(ad); else dxgi_default_adapter(&ad);
    d3d11_device *d;
    HRESULT hr = d3d11_device_create(ad, flags, level, &d);
    IUnknown_Release(ad);
    if (FAILED(hr)) return hr;
    if (out_ctx) { d3d11_dev_addref(d); *out_ctx = (ID3D11DeviceContext *)&d->ctx; }
    if (out_dev) *out_dev = (ID3D11Device *)d; else d3d11_dev_release(d);
    return S_OK;
}

HRESULT WINAPI D3D11CreateDeviceAndSwapChain(IDXGIAdapter *adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT nlevels, UINT sdk,
                                             const DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out_sc, ID3D11Device **out_dev, D3D_FEATURE_LEVEL *out_level, ID3D11DeviceContext **out_ctx)
{
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    if (out_sc) *out_sc = NULL;
    if (!desc || !out_sc) return D3D11CreateDevice(adapter, type, software, flags, levels, nlevels, sdk, out_dev, out_level, out_ctx);
    HRESULT hr = D3D11CreateDevice(adapter, type, software, flags, levels, nlevels, sdk, &dev, out_level, &ctx);
    if (FAILED(hr)) return hr;
    IDXGIFactory *factory = NULL;
    DXGI_SWAP_CHAIN_DESC d = *desc;
    hr = IUnknown_QueryInterface(((d3d11_device *)dev)->adapter, &IID_IDXGIAdapter, (void **)&adapter);
    if (SUCCEEDED(hr)) { hr = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory, (void **)&factory); IDXGIAdapter_Release(adapter); }
    if (SUCCEEDED(hr)) { hr = IDXGIFactory_CreateSwapChain(factory, (IUnknown *)dev, &d, out_sc); IDXGIFactory_Release(factory); }
    if (FAILED(hr)) { ID3D11DeviceContext_Release(ctx); ID3D11Device_Release(dev); if (out_dev) *out_dev = NULL; if (out_ctx) *out_ctx = NULL; return hr; }
    if (out_ctx) *out_ctx = ctx; else ID3D11DeviceContext_Release(ctx);
    if (out_dev) *out_dev = dev; else ID3D11Device_Release(dev);
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) { (void)inst; (void)reason; (void)reserved; return TRUE; }
