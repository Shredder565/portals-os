/*
 * d3d9cube.c - Direct3D 9 demo: a spinning, textured, lit cube. The vertex
 * side is the fixed-function pipeline (world / view / projection, one
 * directional light, a material), the pixel side a ps_2_0 shader
 * (shaders/demo9_ps.hlsl, compiled byte code in shaders/gen/blobs.h) that
 * multiplies the lit colour with a mipmapped texture and moving bands.
 * Vertex and index buffers, D3DFMT_INDEX16, a D24S8 depth buffer.
 */
#define COBJMACROS
#include "d3dtest.h"
#include <d3d9.h>
#include "../scenes/common.h"
#include "../shaders/gen/blobs.h"

static IDirect3DDevice9 *dev;
static IDirect3DVertexBuffer9 *vb;
static IDirect3DIndexBuffer9 *ib;
static IDirect3DTexture9 *tex;
static IDirect3DPixelShader9 *ps;
static int presented_ok = 1;

static void frame(int f, double t)
{
    float world[16], view[16], proj[16], a[16], b[16];
    (void)f;
    m_rot(a, (float)t * 50.0f, 1, 0, 0); m_rot(b, (float)t * 80.0f, 0, 1, 0); m_mul(a, b, world);
    scene_camera(view); proj_d3d(proj, 45.0f, 640.0f / 480.0f, 1.0f, 50.0f);
    IDirect3DDevice9_SetTransform(dev, D3DTS_WORLD, (D3DMATRIX *)world);
    IDirect3DDevice9_SetTransform(dev, D3DTS_VIEW, (D3DMATRIX *)view);
    IDirect3DDevice9_SetTransform(dev, D3DTS_PROJECTION, (D3DMATRIX *)proj);
    float params[4] = { (float)t * 0.8f, 0.45f, 0, 0 };
    IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, params, 1);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(26, 18, 13), 1.0f, 0);
    if (SUCCEEDED(IDirect3DDevice9_BeginScene(dev))) {
        IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(cube_vertex));
        IDirect3DDevice9_SetIndices(dev, ib);
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
        IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, 24, 0, 12);
        IDirect3DDevice9_EndScene(dev);
    }
    if (FAILED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) presented_ok = 0;
}

int main(int argc, char **argv)
{
    if (!dt_window("d3d9cube", "Portals Direct3D 9 - cube")) return 1;
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) { dt_log("FAIL Direct3DCreate9"); return 1; }
    D3DADAPTER_IDENTIFIER9 id;
    D3DCAPS9 caps;
    D3DDISPLAYMODE mode;
    IDirect3D9_GetAdapterIdentifier(d3d, 0, 0, &id); IDirect3D9_GetDeviceCaps(d3d, 0, D3DDEVTYPE_HAL, &caps); IDirect3D9_GetAdapterDisplayMode(d3d, 0, &mode);
    dt_log("adapter \"%s\" modes=%u display=%ux%u vs=%lu.%lu ps=%lu.%lu", id.Description, IDirect3D9_GetAdapterModeCount(d3d, 0, D3DFMT_X8R8G8B8), mode.Width, mode.Height,
           (caps.VertexShaderVersion >> 8) & 255, caps.VertexShaderVersion & 255, (caps.PixelShaderVersion >> 8) & 255, caps.PixelShaderVersion & 255);
    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof pp);
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.hDeviceWindow = g_wnd;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = argc > 1 ? D3DPRESENT_INTERVAL_IMMEDIATE : D3DPRESENT_INTERVAL_ONE;
    HRESULT hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { dt_log("FAIL CreateDevice 0x%08lx", (unsigned long)hr); return 1; }
    dt_log("device backbuffer=%ux%u", pp.BackBufferWidth, pp.BackBufferHeight);
    make_cube();
    void *p;
    hr = IDirect3DDevice9_CreateVertexBuffer(dev, sizeof cube_v, D3DUSAGE_WRITEONLY, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1, D3DPOOL_MANAGED, &vb, NULL);
    if (SUCCEEDED(hr) && SUCCEEDED(IDirect3DVertexBuffer9_Lock(vb, 0, 0, &p, 0))) { memcpy(p, cube_v, sizeof cube_v); IDirect3DVertexBuffer9_Unlock(vb); }
    HRESULT hr2 = IDirect3DDevice9_CreateIndexBuffer(dev, sizeof cube_i, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, NULL);
    if (SUCCEEDED(hr2) && SUCCEEDED(IDirect3DIndexBuffer9_Lock(ib, 0, 0, &p, 0))) { memcpy(p, cube_i, sizeof cube_i); IDirect3DIndexBuffer9_Unlock(ib); }
    HRESULT hr3 = IDirect3DDevice9_CreateTexture(dev, 64, 64, 0, D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, NULL);
    if (SUCCEEDED(hr3)) {
        D3DLOCKED_RECT lr;
        unsigned *px = tex_level(tex_checker, 64, 0);
        if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0))) { for (int y = 0; y < 64; y++) memcpy((char *)lr.pBits + y * lr.Pitch, px + y * 64, 64 * 4); IDirect3DTexture9_UnlockRect(tex, 0); }
        free(px);
        IDirect3DTexture9_GenerateMipSubLevels(tex);
    }
    HRESULT hr4 = IDirect3DDevice9_CreatePixelShader(dev, (const DWORD *)demo9_ps, &ps);
    if (FAILED(hr) || FAILED(hr2) || FAILED(hr3) || FAILED(hr4)) { dt_log("FAIL resources: vb 0x%08lx ib 0x%08lx texture 0x%08lx pixel shader 0x%08lx", (unsigned long)hr, (unsigned long)hr2, (unsigned long)hr3, (unsigned long)hr4); return 1; }
    /* fixed-function vertex state */
    D3DLIGHT9 l;
    D3DMATERIAL9 m;
    memset(&l, 0, sizeof l); memset(&m, 0, sizeof m);
    l.Type = D3DLIGHT_DIRECTIONAL; l.Diffuse.r = l.Diffuse.g = l.Diffuse.b = l.Diffuse.a = 1;
    l.Direction.x = LIGHT_DIR[0]; l.Direction.y = LIGHT_DIR[1]; l.Direction.z = LIGHT_DIR[2];
    m.Diffuse.r = m.Diffuse.g = m.Diffuse.b = m.Diffuse.a = 1; m.Ambient = m.Diffuse;
    IDirect3DDevice9_SetLight(dev, 0, &l); IDirect3DDevice9_LightEnable(dev, 0, TRUE); IDirect3DDevice9_SetMaterial(dev, &m);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, TRUE); IDirect3DDevice9_SetRenderState(dev, D3DRS_AMBIENT, D3DCOLOR_XRGB(70, 70, 70));
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_CW);       /* the cube is counter-clockwise seen from outside */
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, TRUE);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    IDirect3DDevice9_SetPixelShader(dev, ps);
    dt_run(argc, argv, frame);
    dt_log("present %s", presented_ok ? "ok" : "FAILED");
    IDirect3DPixelShader9_Release(ps); IDirect3DTexture9_Release(tex); IDirect3DIndexBuffer9_Release(ib); IDirect3DVertexBuffer9_Release(vb);
    ULONG left = IDirect3DDevice9_Release(dev);
    IDirect3D9_Release(d3d);
    dt_log("exit refs=%lu", (unsigned long)left);
    return 0;
}
