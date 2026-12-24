/*
 * d3d9_main.c - d3d9.dll's entry points: Direct3DCreate9 / Direct3DCreate9Ex
 * and IDirect3D9(Ex): one adapter (the display Portals Core runs on, driven
 * by the pipeline behind win32/opengl/src/drv.h), its modes, formats, caps.
 */
#include "d3d9_priv.h"

typedef struct d3d9_main { IDirect3D9Ex iface; LONG ref; int is_ex; } d3d9_main;
#define ME ((d3d9_main *)iface)

static HRESULT WINAPI d3d_QueryInterface(IDirect3D9Ex *iface, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirect3D9) || (ME->is_ex && IsEqualGUID(iid, &IID_IDirect3D9Ex))) { IDirect3D9Ex_AddRef(iface); *out = iface; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI d3d_AddRef(IDirect3D9Ex *iface) { return (ULONG)InterlockedIncrement(&ME->ref); }
static ULONG WINAPI d3d_Release(IDirect3D9Ex *iface) { LONG r = InterlockedDecrement(&ME->ref); if (!r) free(ME); return (ULONG)r; }
static HRESULT WINAPI d3d_RegisterSoftwareDevice(IDirect3D9Ex *iface, void *init) { (void)iface; (void)init; return D3D_OK; }
static UINT WINAPI d3d_GetAdapterCount(IDirect3D9Ex *iface) { (void)iface; return 1; }
static HRESULT WINAPI d3d_GetAdapterIdentifier(IDirect3D9Ex *iface, UINT a, DWORD flags, D3DADAPTER_IDENTIFIER9 *id)
{
    (void)iface; (void)flags;
    if (a != 0 || !id) return D3DERR_INVALIDCALL;
    memset(id, 0, sizeof *id);
    strcpy(id->Driver, "d3d9.dll"); strcpy(id->Description, "Portals software rasteriser (Direct3D 9)"); strcpy(id->DeviceName, "\\\\.\\DISPLAY1");
    id->DriverVersion.QuadPart = 0x0001000000000002ll; id->VendorId = 0x504F; id->DeviceId = 0x0009; id->WHQLLevel = 0;
    return D3D_OK;
}
static void screen_mode(D3DDISPLAYMODE *m) { m->Width = (UINT)GetSystemMetrics(SM_CXSCREEN); m->Height = (UINT)GetSystemMetrics(SM_CYSCREEN); m->RefreshRate = 60; m->Format = D3DFMT_X8R8G8B8; if (!m->Width) { m->Width = 1024; m->Height = 768; } }
/* the screen's mode and the classic smaller ones (fullscreen: the display mode is changed when the display has that size, else a borderless window with the back buffer stretched) */
static UINT mode_list(D3DDISPLAYMODE *out)
{
    static const UINT sizes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 1024 }, { 1600, 900 }, { 1920, 1080 } };
    D3DDISPLAYMODE cur;
    UINT n = 0;
    screen_mode(&cur);
    for (size_t i = 0; i < PGL_COUNT(sizes); i++) if (sizes[i][0] <= cur.Width && sizes[i][1] <= cur.Height && !(sizes[i][0] == cur.Width && sizes[i][1] == cur.Height)) {
        if (out) { out[n] = cur; out[n].Width = sizes[i][0]; out[n].Height = sizes[i][1]; }
        n++;
    }
    if (out) out[n] = cur;
    return n + 1;
}
static UINT WINAPI d3d_GetAdapterModeCount(IDirect3D9Ex *iface, UINT a, D3DFORMAT f) { (void)iface; return a == 0 && (f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8) ? mode_list(NULL) : 0; }
static HRESULT WINAPI d3d_EnumAdapterModes(IDirect3D9Ex *iface, UINT a, D3DFORMAT f, UINT i, D3DDISPLAYMODE *m)
{
    D3DDISPLAYMODE list[16];
    (void)iface;
    if (a != 0 || !m || (f != D3DFMT_X8R8G8B8 && f != D3DFMT_A8R8G8B8)) return D3DERR_INVALIDCALL;
    if (i >= mode_list(list)) return D3DERR_INVALIDCALL;
    *m = list[i]; m->Format = f;
    return D3D_OK;
}
static HRESULT WINAPI d3d_GetAdapterDisplayMode(IDirect3D9Ex *iface, UINT a, D3DDISPLAYMODE *m) { (void)iface; if (a != 0 || !m) return D3DERR_INVALIDCALL; screen_mode(m); return D3D_OK; }
static HRESULT WINAPI d3d_CheckDeviceType(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DFORMAT disp, D3DFORMAT bb, WINBOOL windowed)
{
    (void)iface; (void)t; (void)windowed;
    if (a != 0) return D3DERR_INVALIDCALL;
    if (disp != D3DFMT_X8R8G8B8 && disp != D3DFMT_A8R8G8B8) return D3DERR_NOTAVAILABLE;
    if (bb != D3DFMT_X8R8G8B8 && bb != D3DFMT_A8R8G8B8 && bb != D3DFMT_UNKNOWN) return D3DERR_NOTAVAILABLE;
    return D3D_OK;
}
static HRESULT WINAPI d3d_CheckDeviceFormat(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DFORMAT adapter, DWORD usage, D3DRESOURCETYPE rtype, D3DFORMAT f)
{
    (void)iface; (void)t; (void)adapter;
    if (a != 0) return D3DERR_INVALIDCALL;
    const d3d9_fmt_info *fi = d3d9_format(f);
    if (rtype == D3DRTYPE_INDEXBUFFER) return f == D3DFMT_INDEX16 || f == D3DFMT_INDEX32 ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (rtype == D3DRTYPE_VERTEXBUFFER) return D3D_OK;
    if (!fi || rtype == D3DRTYPE_VOLUME || rtype == D3DRTYPE_VOLUMETEXTURE) return D3DERR_NOTAVAILABLE;
    if (usage & D3DUSAGE_DEPTHSTENCIL) return fi->depth && rtype != D3DRTYPE_CUBETEXTURE ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (fi->depth) return D3DERR_NOTAVAILABLE;
    /* render targets are BGRA8 inside: the 32-bit formats keep everything, the others would lose bits on a read-back */
    if (usage & D3DUSAGE_RENDERTARGET) return (f == D3DFMT_A8R8G8B8 || f == D3DFMT_X8R8G8B8 || f == D3DFMT_R5G6B5 || f == D3DFMT_A8B8G8R8 || f == D3DFMT_X8B8G8R8) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (usage & (D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE | D3DUSAGE_QUERY_LEGACYBUMPMAP | D3DUSAGE_DMAP)) return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_QUERY_VERTEXTEXTURE) && fi->block) return D3DERR_NOTAVAILABLE;
    return D3D_OK;
}
static HRESULT WINAPI d3d_CheckDeviceMultiSampleType(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DFORMAT f, WINBOOL windowed, D3DMULTISAMPLE_TYPE ms, DWORD *q)
{
    (void)iface; (void)t; (void)f; (void)windowed;
    if (a != 0) return D3DERR_INVALIDCALL;
    if (q) *q = 1;
    return ms == D3DMULTISAMPLE_NONE ? D3D_OK : D3DERR_NOTAVAILABLE;       /* no multisampling in the software rasteriser */
}
static HRESULT WINAPI d3d_CheckDepthStencilMatch(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DFORMAT adapter, D3DFORMAT rt, D3DFORMAT ds)
{
    (void)iface; (void)t; (void)adapter;
    const d3d9_fmt_info *r = d3d9_format(rt), *z = d3d9_format(ds);
    if (a != 0) return D3DERR_INVALIDCALL;
    return r && z && !r->depth && z->depth ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_CheckDeviceFormatConversion(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DFORMAT s, D3DFORMAT dd)
{
    (void)iface; (void)t;
    const d3d9_fmt_info *x = d3d9_format(s), *y = d3d9_format(dd);
    if (a != 0) return D3DERR_INVALIDCALL;
    return x && y && !x->depth && !y->depth ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static HRESULT WINAPI d3d_GetDeviceCaps(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, D3DCAPS9 *c)
{
    (void)iface;
    if (a != 0 || !c) return D3DERR_INVALIDCALL;
    memset(c, 0, sizeof *c);
    c->DeviceType = t == D3DDEVTYPE_REF || t == D3DDEVTYPE_SW ? t : D3DDEVTYPE_HAL; c->AdapterOrdinal = 0;
    c->Caps = D3DCAPS_READ_SCANLINE; c->Caps2 = D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_FULLSCREENGAMMA;
    c->Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
    c->PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_TWO | D3DPRESENT_INTERVAL_THREE | D3DPRESENT_INTERVAL_FOUR;
    c->CursorCaps = D3DCURSORCAPS_COLOR;
    c->DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY |
                 D3DDEVCAPS_TEXTURESYSTEMMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX |
                 D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
    c->PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW | D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPPLANESCALEDPOINTS |
                           D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_SEPARATEALPHABLEND | D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING;
    c->RasterCaps = D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_FOGRANGE |
                    D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS | D3DPRASTERCAPS_COLORPERSPECTIVE;
    c->ZCmpCaps = c->AlphaCmpCaps = 0xFF;
    c->SrcBlendCaps = 0x7FFF; c->DestBlendCaps = 0x7FFF & ~(DWORD)D3DPBLENDCAPS_SRCALPHASAT;
    c->ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
    c->TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
    c->TextureFilterCaps = c->CubeTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV;
    c->LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
    c->MaxTextureWidth = c->MaxTextureHeight = PGL_MAX_TEX_SIZE; c->MaxVolumeExtent = 0; c->MaxTextureRepeat = 32768; c->MaxTextureAspectRatio = PGL_MAX_TEX_SIZE; c->MaxAnisotropy = 1;
    c->MaxVertexW = 1e10f; c->GuardBandLeft = c->GuardBandTop = -32768.0f; c->GuardBandRight = c->GuardBandBottom = 32768.0f;
    c->StencilCaps = 0x1FF;
    c->FVFCaps = 8 | D3DFVFCAPS_PSIZE;
    c->TextureOpCaps = 0x03FFFFFF & ~(DWORD)(D3DTEXOPCAPS_BUMPENVMAP | D3DTEXOPCAPS_BUMPENVMAPLUMINANCE | D3DTEXOPCAPS_PREMODULATE);
    c->MaxTextureBlendStages = 8; c->MaxSimultaneousTextures = 8;
    c->VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER | D3DVTXPCAPS_TEXGEN_SPHEREMAP;
    c->MaxActiveLights = 8; c->MaxUserClipPlanes = 6; c->MaxVertexBlendMatrices = 0; c->MaxVertexBlendMatrixIndex = 0;
    c->MaxPointSize = 256.0f; c->MaxPrimitiveCount = 0x555555; c->MaxVertexIndex = 0xFFFFFF; c->MaxStreams = D3D9_STREAMS; c->MaxStreamStride = 1024;
    c->VertexShaderVersion = D3DVS_VERSION(3, 0); c->MaxVertexShaderConst = 256; c->PixelShaderVersion = D3DPS_VERSION(3, 0); c->PixelShader1xMaxValue = 8.0f;
    c->DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES;
    c->MasterAdapterOrdinal = 0; c->AdapterOrdinalInGroup = 0; c->NumberOfAdaptersInGroup = 1;
    c->DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
    c->NumSimultaneousRTs = 4;
    c->StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
    c->VS20Caps.Caps = 0; c->VS20Caps.DynamicFlowControlDepth = 24; c->VS20Caps.NumTemps = 32; c->VS20Caps.StaticFlowControlDepth = 4;
    c->PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
    c->PS20Caps.DynamicFlowControlDepth = 24; c->PS20Caps.NumTemps = 32; c->PS20Caps.StaticFlowControlDepth = 4; c->PS20Caps.NumInstructionSlots = 512;
    c->VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFLINEAR;
    c->MaxVShaderInstructionsExecuted = c->MaxPShaderInstructionsExecuted = 65535; c->MaxVertexShader30InstructionSlots = c->MaxPixelShader30InstructionSlots = 32768;
    return D3D_OK;
}
static HMONITOR WINAPI d3d_GetAdapterMonitor(IDirect3D9Ex *iface, UINT a) { (void)iface; POINT p = { 0, 0 }; return a == 0 ? MonitorFromPoint(p, MONITOR_DEFAULTTOPRIMARY) : NULL; }
static HRESULT WINAPI d3d_CreateDevice(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out)
{
    d3d9_device *d;
    if (!out) return D3DERR_INVALIDCALL;
    *out = NULL;
    if (a != 0) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_device_create(iface, ME->is_ex, a, t, focus, flags, pp, &d);
    if (SUCCEEDED(hr)) *out = (IDirect3DDevice9 *)&d->iface;
    return hr;
}
static UINT WINAPI d3d_GetAdapterModeCountEx(IDirect3D9Ex *iface, UINT a, const D3DDISPLAYMODEFILTER *f) { return f ? d3d_GetAdapterModeCount(iface, a, f->Format) : 0; }
static HRESULT WINAPI d3d_EnumAdapterModesEx(IDirect3D9Ex *iface, UINT a, const D3DDISPLAYMODEFILTER *f, UINT i, D3DDISPLAYMODEEX *m)
{
    D3DDISPLAYMODE dm;
    if (!f || !m) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d_EnumAdapterModes(iface, a, f->Format, i, &dm);
    if (FAILED(hr)) return hr;
    m->Size = sizeof *m; m->Width = dm.Width; m->Height = dm.Height; m->RefreshRate = dm.RefreshRate; m->Format = dm.Format; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    return D3D_OK;
}
static HRESULT WINAPI d3d_GetAdapterDisplayModeEx(IDirect3D9Ex *iface, UINT a, D3DDISPLAYMODEEX *m, D3DDISPLAYROTATION *rot)
{
    D3DDISPLAYMODE dm;
    (void)iface;
    if (a != 0 || !m) return D3DERR_INVALIDCALL;
    screen_mode(&dm);
    m->Size = sizeof *m; m->Width = dm.Width; m->Height = dm.Height; m->RefreshRate = dm.RefreshRate; m->Format = dm.Format; m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    if (rot) *rot = D3DDISPLAYROTATION_IDENTITY;
    return D3D_OK;
}
static HRESULT WINAPI d3d_CreateDeviceEx(IDirect3D9Ex *iface, UINT a, D3DDEVTYPE t, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *mode, IDirect3DDevice9Ex **out)
{
    d3d9_device *d;
    (void)mode;
    if (!out) return D3DERR_INVALIDCALL;
    *out = NULL;
    if (a != 0) return D3DERR_INVALIDCALL;
    HRESULT hr = d3d9_device_create(iface, 1, a, t, focus, flags, pp, &d);
    if (SUCCEEDED(hr)) *out = &d->iface;
    return hr;
}
static HRESULT WINAPI d3d_GetAdapterLUID(IDirect3D9Ex *iface, UINT a, LUID *luid) { (void)iface; if (a != 0 || !luid) return D3DERR_INVALIDCALL; luid->LowPart = 0x9D3D; luid->HighPart = 0; return D3D_OK; }

static const IDirect3D9ExVtbl d3d_vtbl = {
    d3d_QueryInterface, d3d_AddRef, d3d_Release, d3d_RegisterSoftwareDevice, d3d_GetAdapterCount, d3d_GetAdapterIdentifier, d3d_GetAdapterModeCount, d3d_EnumAdapterModes,
    d3d_GetAdapterDisplayMode, d3d_CheckDeviceType, d3d_CheckDeviceFormat, d3d_CheckDeviceMultiSampleType, d3d_CheckDepthStencilMatch, d3d_CheckDeviceFormatConversion,
    d3d_GetDeviceCaps, d3d_GetAdapterMonitor, d3d_CreateDevice, d3d_GetAdapterModeCountEx, d3d_EnumAdapterModesEx, d3d_GetAdapterDisplayModeEx, d3d_CreateDeviceEx, d3d_GetAdapterLUID,
};

static IDirect3D9Ex *create(int ex)
{
    d3d9_main *m = pgl_zalloc(sizeof *m);
    m->iface.lpVtbl = (IDirect3D9ExVtbl *)&d3d_vtbl;
    m->ref = 1; m->is_ex = ex;
    return &m->iface;
}
IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk) { (void)sdk; return (IDirect3D9 *)create(0); }
HRESULT WINAPI Direct3DCreate9Ex(UINT sdk, IDirect3D9Ex **out) { (void)sdk; if (!out) return D3DERR_INVALIDCALL; *out = create(1); return D3D_OK; }

/* the D3DPERF_* markers of d3d9.dll: nothing listens */
int WINAPI D3DPERF_BeginEvent(D3DCOLOR c, const WCHAR *n) { (void)c; (void)n; return 0; }
int WINAPI D3DPERF_EndEvent(void) { return 0; }
DWORD WINAPI D3DPERF_GetStatus(void) { return 0; }
BOOL WINAPI D3DPERF_QueryRepeatFrame(void) { return FALSE; }
void WINAPI D3DPERF_SetMarker(D3DCOLOR c, const WCHAR *n) { (void)c; (void)n; }
void WINAPI D3DPERF_SetOptions(DWORD o) { (void)o; }
void WINAPI D3DPERF_SetRegion(D3DCOLOR c, const WCHAR *n) { (void)c; (void)n; }

/* opengl32.dll keeps its own current-context pointer; the shared sources want these two symbols */
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) { (void)inst; (void)reason; (void)reserved; return TRUE; }
