/*
 * d3d11cubes.c - Direct3D 11 demo: 27 spinning cubes from one
 * DrawIndexedInstanced. D3D11CreateDeviceAndSwapChain (windowed), a
 * render target view of the back buffer, a D24S8 depth buffer, vertex /
 * index / instance buffers, an input layout with per-instance elements,
 * two constant buffers (the vertex shader's is dynamic and rewritten with
 * Map every frame), compiled vs_4_0 / ps_4_0 shaders (shaders/d11_inst_*.hlsl
 * in shaders/gen/blobs.h), Present with a sync interval.
 */
#define COBJMACROS
#define CINTERFACE
#include "d3dtest.h"
#include <d3d11.h>
#include "../scenes/common.h"
#include "../shaders/gen/blobs.h"

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *sc;
static ID3D11RenderTargetView *rtv;
static ID3D11DepthStencilView *dsv;
static ID3D11Buffer *cb_scene, *cb_light;
static UINT sync_interval;
static int presented_ok = 1;
typedef struct { float ofs[3]; unsigned char col[4]; float size; } inst_data;
#define NINST 27

static void frame(int f, double t)
{
    float world[16], view[16], proj[16], vp[16], a[16], b[16], cs[32];
    (void)f;
    m_rot(a, (float)t * 40.0f, 1, 0, 0); m_rot(b, (float)t * 65.0f, 0, 1, 0); m_mul(a, b, world);
    m_lookat(view, 3.4f * cosf((float)t * 0.3f), 2.2f, 3.4f * sinf((float)t * 0.3f) + 4.5f, 0, 0, 0); proj_d3d(proj, 45.0f, 640.0f / 480.0f, 1.0f, 50.0f);
    m_mul(view, proj, vp);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { cs[i * 4 + j] = vp[j * 4 + i]; cs[16 + i * 4 + j] = world[j * 4 + i]; }
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb_scene, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, cs, sizeof cs); ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb_scene, 0); }
    float clear[4] = { 0.07f, 0.09f, 0.14f, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, dsv);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, clear);
    ID3D11DeviceContext_ClearDepthStencilView(ctx, dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    ID3D11DeviceContext_DrawIndexedInstanced(ctx, 36, NINST, 0, 0, 0);
    if (FAILED(IDXGISwapChain_Present(sc, sync_interval, 0))) presented_ok = 0;
}

int main(int argc, char **argv)
{
    if (!dt_window("d3d11cubes", "Portals Direct3D 11 - instanced cubes")) return 1;
    DXGI_SWAP_CHAIN_DESC sd;
    D3D_FEATURE_LEVEL level = 0;
    memset(&sd, 0, sizeof sd);
    sd.BufferCount = 1; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = g_wnd;
    sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    sync_interval = argc > 1 ? 0 : 1;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &level, &ctx);
    if (FAILED(hr)) { dt_log("FAIL D3D11CreateDeviceAndSwapChain 0x%08lx", (unsigned long)hr); return 1; }
    IDXGISwapChain_GetDesc(sc, &sd);
    IDXGIDevice *xd = NULL; IDXGIAdapter *ad = NULL;
    DXGI_ADAPTER_DESC adesc;
    memset(&adesc, 0, sizeof adesc);
    if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&xd))) { if (SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad))) { IDXGIAdapter_GetDesc(ad, &adesc); IDXGIAdapter_Release(ad); } IDXGIDevice_Release(xd); }
    dt_log("device level=0x%x adapter \"%ls\" backbuffer=%ux%u", (unsigned)level, adesc.Description, sd.BufferDesc.Width, sd.BufferDesc.Height);
    ID3D11Texture2D *bb = NULL, *ds = NULL;
    hr = IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb);
    if (SUCCEEDED(hr)) { hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &rtv); ID3D11Texture2D_Release(bb); }
    D3D11_TEXTURE2D_DESC dd = { sd.BufferDesc.Width, sd.BufferDesc.Height, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 };
    HRESULT hr2 = ID3D11Device_CreateTexture2D(dev, &dd, NULL, &ds);
    if (SUCCEEDED(hr2)) { hr2 = ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)ds, NULL, &dsv); ID3D11Texture2D_Release(ds); }
    if (FAILED(hr) || FAILED(hr2)) { dt_log("FAIL views: back buffer 0x%08lx depth 0x%08lx", (unsigned long)hr, (unsigned long)hr2); return 1; }

    static const D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "OFFSET", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                                                   { "INSTCOLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                                                   { "INSTSIZE", 0, DXGI_FORMAT_R32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 } };
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; ID3D11InputLayout *il = NULL;
    hr = dev->lpVtbl->CreateVertexShader(dev, d11_inst_vs, sizeof d11_inst_vs, NULL, &vs);
    hr2 = dev->lpVtbl->CreatePixelShader(dev, d11_inst_ps, sizeof d11_inst_ps, NULL, &ps);
    HRESULT hr3 = dev->lpVtbl->CreateInputLayout(dev, el, 5, d11_inst_vs, sizeof d11_inst_vs, &il);
    if (FAILED(hr) || FAILED(hr2) || FAILED(hr3)) { dt_log("FAIL shaders: vs 0x%08lx ps 0x%08lx layout 0x%08lx", (unsigned long)hr, (unsigned long)hr2, (unsigned long)hr3); return 1; }
    make_cube();
    inst_data inst[NINST];
    for (int i = 0; i < NINST; i++) {
        inst[i].ofs[0] = (float)(i % 3 - 1) * 1.15f; inst[i].ofs[1] = (float)((i / 3) % 3 - 1) * 1.15f; inst[i].ofs[2] = (float)(i / 9 - 1) * 1.15f;
        inst[i].col[0] = (unsigned char)(70 + (i % 3) * 90); inst[i].col[1] = (unsigned char)(70 + ((i / 3) % 3) * 90); inst[i].col[2] = (unsigned char)(70 + (i / 9) * 90); inst[i].col[3] = 255;
        inst[i].size = 0.26f + 0.05f * (float)(i & 1);
    }
    float light[4] = { LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0 };
    D3D11_BUFFER_DESC bd = { sizeof cube_v, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA init = { cube_v, 0, 0 };
    ID3D11Buffer *vb[2] = { NULL, NULL }, *ib = NULL;
    hr = ID3D11Device_CreateBuffer(dev, &bd, &init, &vb[0]);
    bd.ByteWidth = sizeof inst; init.pSysMem = inst;
    hr2 = ID3D11Device_CreateBuffer(dev, &bd, &init, &vb[1]);
    bd.ByteWidth = sizeof cube_i; bd.BindFlags = D3D11_BIND_INDEX_BUFFER; init.pSysMem = cube_i;
    hr3 = ID3D11Device_CreateBuffer(dev, &bd, &init, &ib);
    bd.ByteWidth = 128; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; bd.Usage = D3D11_USAGE_DYNAMIC; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    HRESULT hr4 = ID3D11Device_CreateBuffer(dev, &bd, NULL, &cb_scene);
    bd.ByteWidth = 16; bd.Usage = D3D11_USAGE_DEFAULT; bd.CPUAccessFlags = 0; init.pSysMem = light;
    HRESULT hr5 = ID3D11Device_CreateBuffer(dev, &bd, &init, &cb_light);
    if (FAILED(hr) || FAILED(hr2) || FAILED(hr3) || FAILED(hr4) || FAILED(hr5)) { dt_log("FAIL buffers"); return 1; }
    D3D11_RASTERIZER_DESC rd;
    ID3D11RasterizerState *rs = NULL;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_BACK; rd.FrontCounterClockwise = TRUE; rd.DepthClipEnable = TRUE;
    ID3D11Device_CreateRasterizerState(dev, &rd, &rs);
    D3D11_VIEWPORT vp = { 0, 0, (float)sd.BufferDesc.Width, (float)sd.BufferDesc.Height, 0, 1 };
    UINT strides[2] = { sizeof(cube_vertex), sizeof(inst_data) }, offs[2] = { 0, 0 };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp); ID3D11DeviceContext_RSSetState(ctx, rs);
    ID3D11DeviceContext_IASetInputLayout(ctx, il); ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 2, vb, strides, offs);
    ID3D11DeviceContext_IASetIndexBuffer(ctx, ib, DXGI_FORMAT_R16_UINT, 0); ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cb_scene); ID3D11DeviceContext_PSSetConstantBuffers(ctx, 1, 1, &cb_light);
    dt_run(argc, argv, frame);
    dt_log("present %s", presented_ok ? "ok" : "FAILED");
    ID3D11DeviceContext_ClearState(ctx);
    ID3D11RasterizerState_Release(rs); ID3D11Buffer_Release(cb_light); ID3D11Buffer_Release(cb_scene); ID3D11Buffer_Release(ib); ID3D11Buffer_Release(vb[0]); ID3D11Buffer_Release(vb[1]);
    ID3D11InputLayout_Release(il); ID3D11PixelShader_Release(ps); ID3D11VertexShader_Release(vs);
    ID3D11DepthStencilView_Release(dsv); ID3D11RenderTargetView_Release(rtv);
    IDXGISwapChain_Release(sc); ID3D11DeviceContext_Release(ctx);
    ULONG left = ID3D11Device_Release(dev);
    dt_log("exit refs=%lu", (unsigned long)left);
    return 0;
}
