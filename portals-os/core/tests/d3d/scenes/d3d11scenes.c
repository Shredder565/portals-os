/*
 * d3d11scenes.c - Direct3D 11 scenes for the host harness: a Windows program
 * that renders each scene into a 256x256 R8G8B8A8 texture with our
 * d3d11.dll (no window needed), copies it to a staging texture, maps it
 * and writes OUTDIR/NAME.ppm. tests/d3d/run.sh runs it under Wine with
 * d3d11.dll and dxgi.dll as native overrides and compares the images with
 * glref.c's (the same scenes through OpenGL: Portals GL and Mesa). It also
 * checks the API around it: feature levels, DXGI factory / adapter / output,
 * a swap chain without a window, the calls that must answer E_NOTIMPL.
 *
 *   d3d11scenes OUTDIR [NAME...]
 */
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include "common.h"
#include "../shaders/gen/blobs.h"

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11Texture2D *rt_tex, *ds_tex;
static ID3D11RenderTargetView *rtv;
static ID3D11DepthStencilView *dsv;
static int failures, checks;
#define CHK(hr, what) do { HRESULT h_ = (hr); if (FAILED(h_)) { printf("FAIL d3d11 scene: %s: 0x%08lx\n", what, (unsigned long)h_); failures++; } } while (0)
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL d3d11 api: "); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define BLOB(b) (b), sizeof(b)

/* ---- helpers ---- */
static ID3D11Buffer *make_buffer(const void *data, UINT size, UINT bind, int dynamic)
{
    D3D11_BUFFER_DESC d = { size, dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT, bind, dynamic ? D3D11_CPU_ACCESS_WRITE : 0, 0, 0 };
    D3D11_SUBRESOURCE_DATA init = { data, 0, 0 };
    ID3D11Buffer *b = NULL;
    CHK(ID3D11Device_CreateBuffer(dev, &d, data ? &init : NULL, &b), "CreateBuffer");
    return b;
}
static void transpose(const float *m, float *t) { for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) t[i * 4 + j] = m[j * 4 + i]; }
static ID3D11ShaderResourceView *make_texture(unsigned (*fn)(int, int, int), int size, int mips)
{
    /* level 0 from the function (as R8G8B8A8); the other levels by GenerateMips */
    D3D11_TEXTURE2D_DESC d = { (UINT)size, (UINT)size, mips ? 0 : 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | (mips ? D3D11_BIND_RENDER_TARGET : 0), 0, mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0 };
    ID3D11Texture2D *t = NULL;
    ID3D11ShaderResourceView *v = NULL;
    unsigned *px = tex_level(fn, size, 0);
    unsigned char *rgba = malloc((size_t)size * size * 4);
    for (int i = 0; i < size * size; i++) { rgba[i * 4] = (unsigned char)(px[i] >> 16); rgba[i * 4 + 1] = (unsigned char)(px[i] >> 8); rgba[i * 4 + 2] = (unsigned char)px[i]; rgba[i * 4 + 3] = (unsigned char)(px[i] >> 24); }
    CHK(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t), "CreateTexture2D");
    if (t) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)t, 0, NULL, rgba, (UINT)size * 4, 0);
        CHK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &v), "CreateShaderResourceView");
        if (mips && v) ID3D11DeviceContext_GenerateMips(ctx, v);
        ID3D11Texture2D_Release(t);              /* the view keeps it */
    }
    free(px); free(rgba);
    return v;
}
static ID3D11SamplerState *make_sampler(D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE a)
{
    D3D11_SAMPLER_DESC d;
    ID3D11SamplerState *s = NULL;
    memset(&d, 0, sizeof d);
    d.Filter = f; d.AddressU = d.AddressV = d.AddressW = a; d.MaxAnisotropy = 1; d.ComparisonFunc = D3D11_COMPARISON_NEVER; d.MaxLOD = D3D11_FLOAT32_MAX;
    CHK(ID3D11Device_CreateSamplerState(dev, &d, &s), "CreateSamplerState");
    return s;
}
static ID3D11RasterizerState *make_raster(D3D11_CULL_MODE cull, BOOL scissor)
{
    D3D11_RASTERIZER_DESC d;
    ID3D11RasterizerState *s = NULL;
    memset(&d, 0, sizeof d);
    d.FillMode = D3D11_FILL_SOLID; d.CullMode = cull; d.FrontCounterClockwise = TRUE; d.DepthClipEnable = TRUE; d.ScissorEnable = scissor;   /* right-handed scenes */
    CHK(ID3D11Device_CreateRasterizerState(dev, &d, &s), "CreateRasterizerState");
    return s;
}
static ID3D11DepthStencilState *make_ds(BOOL depth, BOOL write, D3D11_COMPARISON_FUNC func, BOOL stencil, D3D11_COMPARISON_FUNC sfunc, D3D11_STENCIL_OP pass)
{
    D3D11_DEPTH_STENCIL_DESC d;
    ID3D11DepthStencilState *s = NULL;
    memset(&d, 0, sizeof d);
    d.DepthEnable = depth; d.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO; d.DepthFunc = func;
    d.StencilEnable = stencil; d.StencilReadMask = d.StencilWriteMask = 0xFF;
    d.FrontFace.StencilFunc = d.BackFace.StencilFunc = sfunc; d.FrontFace.StencilPassOp = d.BackFace.StencilPassOp = pass;
    d.FrontFace.StencilFailOp = d.BackFace.StencilFailOp = d.FrontFace.StencilDepthFailOp = d.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    CHK(ID3D11Device_CreateDepthStencilState(dev, &d, &s), "CreateDepthStencilState");
    return s;
}
static ID3D11BlendState *make_blend(BOOL on, D3D11_BLEND src, D3D11_BLEND dst, UINT8 mask)
{
    D3D11_BLEND_DESC d;
    ID3D11BlendState *s = NULL;
    memset(&d, 0, sizeof d);
    d.RenderTarget[0].BlendEnable = on; d.RenderTarget[0].SrcBlend = src; d.RenderTarget[0].DestBlend = dst; d.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    d.RenderTarget[0].RenderTargetWriteMask = mask;
    CHK(ID3D11Device_CreateBlendState(dev, &d, &s), "CreateBlendState");
    return s;
}
static void set_viewport(float x, float y, float w, float h) { D3D11_VIEWPORT vp = { x, y, w, h, 0, 1 }; ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp); }
static void begin(void)
{
    float c[4] = { CLEAR_RGB[0], CLEAR_RGB[1], CLEAR_RGB[2], 1 };
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, dsv);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, c);
    ID3D11DeviceContext_ClearDepthStencilView(ctx, dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    set_viewport(0, 0, SW, SH);
}
#define REL(p) do { if (p) (p)->lpVtbl->Release(p); } while (0)

/* coloured clip-space vertices: position, R8G8B8A8_UNORM colour */
typedef struct { float p[3]; unsigned char c[4]; } cvert;
typedef struct { ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11InputLayout *il; } pipe2d;
static pipe2d color_pipe(void)
{
    static const D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    pipe2d p = { 0 };
    CHK(dev->lpVtbl->CreateVertexShader(dev, BLOB(d11_color_vs), NULL, &p.vs), "CreateVertexShader");
    CHK(dev->lpVtbl->CreatePixelShader(dev, BLOB(d11_color_ps), NULL, &p.ps), "CreatePixelShader");
    CHK(dev->lpVtbl->CreateInputLayout(dev, el, 2, BLOB(d11_color_vs), &p.il), "CreateInputLayout");
    ID3D11DeviceContext_VSSetShader(ctx, p.vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, p.ps, NULL, 0); ID3D11DeviceContext_IASetInputLayout(ctx, p.il);
    return p;
}
static void draw_cverts(const cvert *v, UINT n, D3D11_PRIMITIVE_TOPOLOGY topo)
{
    ID3D11Buffer *b = make_buffer(v, n * sizeof *v, D3D11_BIND_VERTEX_BUFFER, 0);
    UINT stride = sizeof *v, off = 0;
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &b, &stride, &off);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, topo);
    ID3D11DeviceContext_Draw(ctx, n, 0);
    REL(b);                                      /* still bound: the context keeps it until the next one is set */
}
static void quad(float x0, float y0, float x1, float y1, float z, unsigned c0, unsigned c1)      /* clip space; c = 0xAARRGGBB, c0 left, c1 right */
{
    #define C(c) { (unsigned char)((c) >> 16), (unsigned char)((c) >> 8), (unsigned char)(c), (unsigned char)((c) >> 24) }
    cvert v[4] = { { { x0, y1, z }, C(c0) }, { { x1, y1, z }, C(c1) }, { { x0, y0, z }, C(c0) }, { { x1, y0, z }, C(c1) } };
    #undef C
    draw_cverts(v, 4, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
}
#define ARGB(a, r, g, b) (((unsigned)(a) << 24) | ((unsigned)(r) << 16) | ((unsigned)(g) << 8) | (unsigned)(b))

/* 1. triangles with vertex colours and a depth test, a viewport, a scissor rectangle */
static void scene_d11_triangle(void)
{
    begin();
    pipe2d p = color_pipe();
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_NONE, FALSE), *rs_sc = make_raster(D3D11_CULL_NONE, TRUE);
    ID3D11DeviceContext_RSSetState(ctx, rs);
    static const cvert tris[6] = {
        { { -0.8f, -0.7f, 0.5f }, { 255, 30, 30, 255 } }, { { 0.1f, 0.8f, 0.5f }, { 30, 255, 30, 255 } }, { { 0.7f, -0.5f, 0.5f }, { 30, 30, 255, 255 } },
        { { -0.6f, 0.6f, 0.2f }, { 250, 230, 40, 255 } }, { { 0.9f, 0.5f, 0.8f }, { 250, 230, 40, 255 } }, { { 0.0f, -0.9f, 0.8f }, { 40, 230, 250, 255 } },     /* in front on the left, behind on the right */
    };
    draw_cverts(tris, 6, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    set_viewport(160, 16, 80, 64);
    quad(-1, -1, 1, 1, 0.1f, ARGB(255, 200, 60, 200), ARGB(255, 60, 200, 60));
    set_viewport(0, 0, SW, SH);
    D3D11_RECT sc = { 20, 180, 120, 240 };
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc); ID3D11DeviceContext_RSSetState(ctx, rs_sc);
    quad(-1, -1, 1, 1, 0.05f, ARGB(255, 240, 240, 240), ARGB(255, 40, 80, 160));
    REL(rs); REL(rs_sc); REL(p.vs); REL(p.ps); REL(p.il);
}

/* 2. the lit, textured, mipmapped cube: indexed, two constant buffers (one dynamic: Map, one UpdateSubresource), GenerateMips */
typedef struct { float wvp[16], world[16]; } cb_scene;
typedef struct { float light[4], eye[4], tint[4]; } cb_light;
static void phong_cube(float t, float aspect)
{
    static const D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; ID3D11InputLayout *il = NULL;
    CHK(dev->lpVtbl->CreateVertexShader(dev, BLOB(d11_phong_vs), NULL, &vs), "CreateVertexShader (vs_5_0)");
    CHK(dev->lpVtbl->CreatePixelShader(dev, BLOB(d11_phong_ps), NULL, &ps), "CreatePixelShader (ps_5_0)");
    CHK(dev->lpVtbl->CreateInputLayout(dev, el, 3, BLOB(d11_phong_vs), &il), "CreateInputLayout");
    float world[16], view[16], proj[16], wvp[16];
    scene_world(world, t); scene_camera(view); proj_d3d(proj, 45.0f, aspect, 1.0f, 50.0f);
    m_mul(world, view, wvp); m_mul(wvp, proj, wvp);
    cb_scene cs; cb_light cl = { { LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0 }, { 2.2f, 1.8f, 3.5f, 1 }, { 1.0f, 0.9f, 0.8f, 1 } };
    transpose(wvp, cs.wvp); transpose(world, cs.world);
    ID3D11Buffer *b0 = make_buffer(NULL, sizeof cs, D3D11_BIND_CONSTANT_BUFFER, 1), *b1 = make_buffer(NULL, sizeof cl, D3D11_BIND_CONSTANT_BUFFER, 0);
    D3D11_MAPPED_SUBRESOURCE m;
    CHK(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)b0, 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "Map(constant buffer)");
    memcpy(m.pData, &cs, sizeof cs);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)b0, 0);
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)b1, 0, NULL, &cl, 0, 0);
    /* the vertices start at 4 in the buffer and the indices at 6: BaseVertexLocation and StartIndexLocation */
    cube_vertex vdata[28]; unsigned short idata[42];
    memset(vdata, 0, sizeof vdata); memset(idata, 0, sizeof idata);
    memcpy(vdata + 4, cube_v, sizeof cube_v); memcpy(idata + 6, cube_i, sizeof cube_i);
    ID3D11Buffer *vb = make_buffer(vdata, sizeof vdata, D3D11_BIND_VERTEX_BUFFER, 0), *ib = make_buffer(idata, sizeof idata, D3D11_BIND_INDEX_BUFFER, 0);
    ID3D11ShaderResourceView *tex = make_texture(tex_checker, 64, 1);
    ID3D11SamplerState *smp = make_sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP);
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_BACK, FALSE);
    ID3D11DepthStencilState *ds = make_ds(TRUE, TRUE, D3D11_COMPARISON_LESS_EQUAL, FALSE, D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_KEEP);
    UINT stride = sizeof(cube_vertex), off = 0;
    ID3D11DeviceContext_IASetInputLayout(ctx, il); ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &off);
    ID3D11DeviceContext_IASetIndexBuffer(ctx, ib, DXGI_FORMAT_R16_UINT, 0); ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &b0); ID3D11DeviceContext_PSSetConstantBuffers(ctx, 1, 1, &b1);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &tex); ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &smp);
    ID3D11DeviceContext_RSSetState(ctx, rs); ID3D11DeviceContext_OMSetDepthStencilState(ctx, ds, 0);
    ID3D11DeviceContext_DrawIndexed(ctx, 36, 6, 4);
    ID3D11ShaderResourceView *none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    REL(vs); REL(ps); REL(il); REL(b0); REL(b1); REL(vb); REL(ib); REL(tex); REL(smp); REL(rs); REL(ds);
}
static void scene_d11_cube(void) { begin(); phong_cube(0, 1.0f); }

/* 3. instancing: 9 cubes from one DrawIndexedInstanced, a second vertex buffer with per-instance offset, colour and size */
typedef struct { float ofs[3]; unsigned char col[4]; float size; } inst_data;
static void scene_d11_instanced(void)
{
    static const D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "OFFSET", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                                                   { "INSTCOLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                                                   { "INSTSIZE", 0, DXGI_FORMAT_R32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 } };
    begin();
    ID3D11VertexShader *vs = NULL; ID3D11PixelShader *ps = NULL; ID3D11InputLayout *il = NULL;
    CHK(dev->lpVtbl->CreateVertexShader(dev, BLOB(d11_inst_vs), NULL, &vs), "CreateVertexShader");
    CHK(dev->lpVtbl->CreatePixelShader(dev, BLOB(d11_inst_ps), NULL, &ps), "CreatePixelShader");
    CHK(dev->lpVtbl->CreateInputLayout(dev, el, 5, BLOB(d11_inst_vs), &il), "CreateInputLayout");
    float world[16], view[16], proj[16], vp[16];
    scene_world(world, 20); m_lookat(view, 0.6f, 1.0f, 5.5f, 0, 0, 0); proj_d3d(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    m_mul(view, proj, vp);
    cb_scene cs; float light[4] = { LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0 };
    transpose(vp, cs.wvp); transpose(world, cs.world);
    inst_data inst[10];                              /* instance 0 of the buffer is skipped: StartInstanceLocation = 1 */
    memset(inst, 0, sizeof inst);
    for (int i = 0; i < 9; i++) instance_values(i, inst[i + 1].ofs, inst[i + 1].col, &inst[i + 1].size);
    ID3D11Buffer *b0 = make_buffer(&cs, sizeof cs, D3D11_BIND_CONSTANT_BUFFER, 0), *b1 = make_buffer(light, sizeof light, D3D11_BIND_CONSTANT_BUFFER, 0);
    ID3D11Buffer *vb[2] = { make_buffer(cube_v, sizeof cube_v, D3D11_BIND_VERTEX_BUFFER, 0), make_buffer(inst, sizeof inst, D3D11_BIND_VERTEX_BUFFER, 0) };
    /* 32-bit indices this time */
    unsigned idx32[36];
    for (int i = 0; i < 36; i++) idx32[i] = cube_i[i];
    ID3D11Buffer *ib = make_buffer(idx32, sizeof idx32, D3D11_BIND_INDEX_BUFFER, 0);
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_BACK, FALSE);
    UINT strides[2] = { sizeof(cube_vertex), sizeof(inst_data) }, offs[2] = { 0, 0 };
    ID3D11DeviceContext_IASetInputLayout(ctx, il); ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 2, vb, strides, offs);
    ID3D11DeviceContext_IASetIndexBuffer(ctx, ib, DXGI_FORMAT_R32_UINT, 0); ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &b0); ID3D11DeviceContext_PSSetConstantBuffers(ctx, 1, 1, &b1);
    ID3D11DeviceContext_RSSetState(ctx, rs); ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);      /* the default: depth test LESS, writes on */
    ID3D11DeviceContext_DrawIndexedInstanced(ctx, 36, 9, 0, 0, 1);
    REL(vs); REL(ps); REL(il); REL(b0); REL(b1); REL(vb[0]); REL(vb[1]); REL(ib); REL(rs);
}

/* 4. blending, depth and stencil states, the colour write mask */
static void scene_d11_blend(void)
{
    begin();
    pipe2d p = color_pipe();
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_NONE, FALSE);
    ID3D11DepthStencilState *nodepth = make_ds(FALSE, FALSE, D3D11_COMPARISON_ALWAYS, FALSE, D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_KEEP);
    ID3D11DepthStencilState *lequal = make_ds(TRUE, TRUE, D3D11_COMPARISON_LESS_EQUAL, FALSE, D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_KEEP);
    ID3D11DepthStencilState *st_write = make_ds(FALSE, FALSE, D3D11_COMPARISON_ALWAYS, TRUE, D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_REPLACE);
    ID3D11DepthStencilState *st_equal = make_ds(FALSE, FALSE, D3D11_COMPARISON_ALWAYS, TRUE, D3D11_COMPARISON_EQUAL, D3D11_STENCIL_OP_KEEP);
    ID3D11BlendState *alpha = make_blend(TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, 15), *add = make_blend(TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, 15);
    ID3D11BlendState *nocolor = make_blend(FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, 0), *redblue = make_blend(FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_BLUE);
    float bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_RSSetState(ctx, rs);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, nodepth, 0);
    quad(-0.875f, 0.125f, 0.875f, 0.875f, 0.5f, ARGB(255, 30, 60, 200), ARGB(255, 220, 200, 40));          /* the ground */
    ID3D11DeviceContext_OMSetBlendState(ctx, alpha, bf, 0xFFFFFFFFu);
    quad(-0.5f, -0.125f, 0.5f, 0.625f, 0.5f, ARGB(128, 255, 40, 40), ARGB(200, 40, 255, 80));              /* alpha-blended over it */
    ID3D11DeviceContext_OMSetBlendState(ctx, add, bf, 0xFFFFFFFFu);
    quad(0.25f, 0.375f, 0.75f, 0.75f, 0.5f, ARGB(255, 60, 60, 60), ARGB(255, 120, 0, 120));               /* added */
    ID3D11DeviceContext_OMSetBlendState(ctx, redblue, bf, 0xFFFFFFFFu);
    quad(-0.75f, 0.5f, -0.25f, 0.8125f, 0.5f, ARGB(255, 255, 255, 255), ARGB(255, 0, 0, 0));               /* only red and blue are written */
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    /* depth: a near quad, then a far one that only shows beside it (LESS_EQUAL), then one at the same depth that replaces it */
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, lequal, 0);
    quad(-0.875f, -0.875f, -0.25f, -0.25f, 0.25f, ARGB(255, 240, 120, 30), ARGB(255, 240, 220, 30));
    quad(-0.625f, -0.75f, 0.0f, -0.375f, 0.75f, ARGB(255, 40, 200, 220), ARGB(255, 40, 80, 220));
    quad(-0.8125f, -0.8125f, -0.5f, -0.625f, 0.25f, ARGB(255, 250, 250, 250), ARGB(255, 120, 120, 120));
    /* stencil: a mask without colour, then a quad only inside it */
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, st_write, 3);
    ID3D11DeviceContext_OMSetBlendState(ctx, nocolor, bf, 0xFFFFFFFFu);
    quad(0.25f, -0.75f, 0.75f, -0.25f, 0.5f, 0, 0);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, st_equal, 3);
    quad(0.0f, -0.875f, 0.5f, -0.5f, 0.5f, ARGB(255, 250, 250, 250), ARGB(255, 90, 200, 250));
    quad(0.5f, -0.5f, 0.9375f, -0.125f, 0.5f, ARGB(255, 250, 90, 160), ARGB(255, 250, 220, 90));
    REL(rs); REL(nodepth); REL(lequal); REL(st_write); REL(st_equal); REL(alpha); REL(add); REL(nocolor); REL(redblue); REL(p.vs); REL(p.ps); REL(p.il);
}

/* textured quads through d11_tex_vs / d11_tex_ps */
typedef struct { float p[3]; unsigned char c[4]; float uv[2]; } tvert;
typedef struct { ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11InputLayout *il; ID3D11Buffer *cb; } pipetex;
static pipetex tex_pipe(const float *wvp)
{
    static const D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                                                   { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    pipetex p = { 0 };
    float t[16];
    transpose(wvp, t);
    CHK(dev->lpVtbl->CreateVertexShader(dev, BLOB(d11_tex_vs), NULL, &p.vs), "CreateVertexShader");
    CHK(dev->lpVtbl->CreatePixelShader(dev, BLOB(d11_tex_ps), NULL, &p.ps), "CreatePixelShader");
    CHK(dev->lpVtbl->CreateInputLayout(dev, el, 3, BLOB(d11_tex_vs), &p.il), "CreateInputLayout");
    p.cb = make_buffer(t, sizeof t, D3D11_BIND_CONSTANT_BUFFER, 0);
    ID3D11DeviceContext_VSSetShader(ctx, p.vs, NULL, 0); ID3D11DeviceContext_PSSetShader(ctx, p.ps, NULL, 0); ID3D11DeviceContext_IASetInputLayout(ctx, p.il);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &p.cb);
    return p;
}
static void tquad(float x0, float y0, float x1, float y1, unsigned c_right)       /* v = 0 at the top edge y1 */
{
    tvert v[4] = { { { x0, y1, 0 }, { 255, 255, 255, 255 }, { 0, 0 } }, { { x1, y1, 0 }, { (unsigned char)(c_right >> 16), (unsigned char)(c_right >> 8), (unsigned char)c_right, 255 }, { 1, 0 } },
                   { { x0, y0, 0 }, { 255, 255, 255, 255 }, { 0, 1 } }, { { x1, y0, 0 }, { (unsigned char)(c_right >> 16), (unsigned char)(c_right >> 8), (unsigned char)c_right, 255 }, { 1, 1 } } };
    ID3D11Buffer *b = make_buffer(v, sizeof v, D3D11_BIND_VERTEX_BUFFER, 0);
    UINT stride = sizeof v[0], off = 0;
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &b, &stride, &off);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_Draw(ctx, 4, 0);
    REL(b);
}

/* 5. render to a texture with its own depth buffer (D32_FLOAT), use it on a quad in perspective, copy a part of it into a corner */
static void scene_d11_rt(void)
{
    D3D11_TEXTURE2D_DESC td = { 128, 128, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    D3D11_TEXTURE2D_DESC dd = { 128, 128, 1, 1, DXGI_FORMAT_D32_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 };
    ID3D11Texture2D *t = NULL, *d = NULL; ID3D11RenderTargetView *trtv = NULL; ID3D11DepthStencilView *tdsv = NULL; ID3D11ShaderResourceView *tsrv = NULL;
    CHK(ID3D11Device_CreateTexture2D(dev, &td, NULL, &t), "CreateTexture2D(render target)"); CHK(ID3D11Device_CreateTexture2D(dev, &dd, NULL, &d), "CreateTexture2D(D32_FLOAT)");
    if (!t || !d) return;
    CHK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t, NULL, &trtv), "CreateRenderTargetView");
    CHK(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)d, NULL, &tdsv), "CreateDepthStencilView");
    CHK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &tsrv), "CreateShaderResourceView");
    float c[4] = { 20 / 255.0f, 50 / 255.0f, 90 / 255.0f, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &trtv, tdsv);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, trtv, c); ID3D11DeviceContext_ClearDepthStencilView(ctx, tdsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
    set_viewport(0, 0, 128, 128);
    phong_cube(70, 1.0f);
    begin();
    float world[16], view[16], proj[16], wvp[16];
    m_rot(world, -35, 0, 1, 0); m_lookat(view, 0, 0.4f, 3.2f, 0, 0, 0); proj_d3d(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    m_mul(world, view, wvp); m_mul(wvp, proj, wvp);
    pipetex p = tex_pipe(wvp);
    ID3D11SamplerState *smp = make_sampler(D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP);
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_NONE, FALSE);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &tsrv); ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &smp); ID3D11DeviceContext_RSSetState(ctx, rs);
    tquad(-1, -1, 1, 1, 0xC0FFC0);
    ID3D11ShaderResourceView *none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    D3D11_BOX box = { 16, 16, 0, 88, 88, 1 };
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)rt_tex, 0, 176, 8, 0, (ID3D11Resource *)t, 0, &box);
    REL(p.vs); REL(p.ps); REL(p.il); REL(p.cb); REL(smp); REL(rs); REL(tsrv); REL(trtv); REL(tdsv); REL(t); REL(d);
}

/* 6. block-compressed textures: BC1 with initial data, BC3 (alpha blended) through UpdateSubresource, an A8 and an R8 texture */
static ID3D11ShaderResourceView *bc_texture(unsigned (*fn)(int, int, int), int size, int kind, int by_update)
{
    D3D11_TEXTURE2D_DESC d = { (UINT)size, (UINT)size, 1, 1, kind == 1 ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_BC3_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
    unsigned char *blocks = bc_encode(fn, size, kind);
    D3D11_SUBRESOURCE_DATA init = { blocks, (UINT)(size / 4) * (kind == 1 ? 8 : 16), 0 };
    ID3D11Texture2D *t = NULL; ID3D11ShaderResourceView *v = NULL;
    CHK(ID3D11Device_CreateTexture2D(dev, &d, by_update ? NULL : &init, &t), "CreateTexture2D(BC)");
    if (t && by_update) ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)t, 0, NULL, blocks, init.SysMemPitch, 0);
    if (t) { CHK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &v), "CreateShaderResourceView(BC)"); ID3D11Texture2D_Release(t); }
    free(blocks);
    return v;
}
static ID3D11ShaderResourceView *byte_texture(DXGI_FORMAT f, int size)
{
    D3D11_TEXTURE2D_DESC d = { (UINT)size, (UINT)size, 1, 1, f, { 1, 0 }, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0 };
    ID3D11Texture2D *t = NULL; ID3D11ShaderResourceView *v = NULL;
    D3D11_MAPPED_SUBRESOURCE m;
    CHK(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t), "CreateTexture2D(8 bit)");
    if (!t) return NULL;
    CHK(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)t, 0, D3D11_MAP_WRITE_DISCARD, 0, &m), "Map(texture)");
    for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) ((unsigned char *)m.pData)[y * m.RowPitch + x] = (unsigned char)(tex_dots(x, y, size) >> 24);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)t, 0);
    CHK(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t, NULL, &v), "CreateShaderResourceView");
    ID3D11Texture2D_Release(t);
    return v;
}
static void scene_d11_bc(void)
{
    float id[16];
    begin();
    m_identity(id);
    pipetex p = tex_pipe(id);
    ID3D11ShaderResourceView *bc1 = bc_texture(tex_checker, 64, 1, 0), *bc3 = bc_texture(tex_dots, 64, 5, 1), *a8 = byte_texture(DXGI_FORMAT_A8_UNORM, 32), *r8 = byte_texture(DXGI_FORMAT_R8_UNORM, 32);
    ID3D11SamplerState *lin = make_sampler(D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP), *pt = make_sampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP);
    ID3D11RasterizerState *rs = make_raster(D3D11_CULL_NONE, FALSE);
    ID3D11DepthStencilState *nodepth = make_ds(FALSE, FALSE, D3D11_COMPARISON_ALWAYS, FALSE, D3D11_COMPARISON_ALWAYS, D3D11_STENCIL_OP_KEEP);
    ID3D11BlendState *alpha = make_blend(TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, 15);
    float bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_RSSetState(ctx, rs); ID3D11DeviceContext_OMSetDepthStencilState(ctx, nodepth, 0);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &lin);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &bc1);
    tquad(-0.9375f, 0.0625f, -0.0625f, 0.9375f, 0xFFFFFF);
    ID3D11DeviceContext_OMSetBlendState(ctx, alpha, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &bc3);
    tquad(-0.5f, -0.5f, 0.5f, 0.5f, 0xFFFFFF);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &pt);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &a8);          /* (0, 0, 0, a): black discs blended in */
    tquad(0.125f, 0.125f, 0.875f, 0.875f, 0xFFFFFF);
    ID3D11DeviceContext_OMSetBlendState(ctx, NULL, NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &r8);          /* (r, 0, 0, 1) */
    tquad(-0.875f, -0.9375f, -0.125f, -0.4375f, 0xFFFFFF);
    REL(p.vs); REL(p.ps); REL(p.il); REL(p.cb); REL(bc1); REL(bc3); REL(a8); REL(r8); REL(lin); REL(pt); REL(rs); REL(nodepth); REL(alpha);
}

static const struct { const char *name; void (*fn)(void); } scenes[] = {
    { "d11_triangle", scene_d11_triangle }, { "d11_cube", scene_d11_cube }, { "d11_instanced", scene_d11_instanced }, { "d11_blend", scene_d11_blend },
    { "d11_rt", scene_d11_rt }, { "d11_bc", scene_d11_bc },
};

/* ---- the API around the scenes ---- */
static void api_checks(void)
{
    static const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL got = 0;
    ID3D11Device *d = NULL; ID3D11DeviceContext *c = NULL; IDXGISwapChain *sc = NULL;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want, 3, D3D11_SDK_VERSION, NULL, &got, NULL);
    CHECK(hr == S_FALSE && got == D3D_FEATURE_LEVEL_11_0, "D3D11CreateDevice without outputs picks 11_0 from { 11_1, 11_0, 10_0 } (hr 0x%08lx, level 0x%x)", (unsigned long)hr, got);
    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, want + 2, 1, D3D11_SDK_VERSION, &d, &got, &c);
    CHECK(SUCCEEDED(hr) && got == D3D_FEATURE_LEVEL_10_0 && d && ID3D11Device_GetFeatureLevel(d) == D3D_FEATURE_LEVEL_10_0, "a 10_0 device when only 10_0 is asked for");
    if (d) { ID3D11DeviceContext_Release(c); CHECK(ID3D11Device_Release(d) == 0, "the 10_0 device is destroyed by its last Release"); }

    /* a device with a swap chain that has no window: buffers, Present, ResizeBuffers */
    DXGI_SWAP_CHAIN_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = 64; sd.BufferDesc.Height = 48; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 1; sd.Windowed = TRUE;
    hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &d, &got, &c);
    CHECK(SUCCEEDED(hr) && sc && d && c && got == D3D_FEATURE_LEVEL_11_0, "D3D11CreateDeviceAndSwapChain (hr 0x%08lx)", (unsigned long)hr);
    if (FAILED(hr)) return;
    ID3D11Texture2D *bb = NULL; ID3D11RenderTargetView *v = NULL;
    D3D11_TEXTURE2D_DESC td;
    CHECK(SUCCEEDED(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&bb)) && bb, "IDXGISwapChain::GetBuffer(ID3D11Texture2D)");
    if (bb) {
        ID3D11Texture2D_GetDesc(bb, &td);
        CHECK(td.Width == 64 && td.Height == 48 && td.Format == DXGI_FORMAT_R8G8B8A8_UNORM && (td.BindFlags & D3D11_BIND_RENDER_TARGET), "the back buffer is a 64x48 render target");
        CHECK(SUCCEEDED(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)bb, NULL, &v)), "a render target view of the back buffer");
        float red[4] = { 1, 0, 0, 1 };
        ID3D11DeviceContext_ClearRenderTargetView(c, v, red);
        CHECK(SUCCEEDED(IDXGISwapChain_Present(sc, 1, 0)) && SUCCEEDED(IDXGISwapChain_Present(sc, 0, 0)), "Present with sync interval 1 and 0");
        UINT n = 0;
        IDXGISwapChain_GetLastPresentCount(sc, &n);
        CHECK(n == 2, "GetLastPresentCount = %u", n);
        CHECK(IDXGISwapChain_ResizeBuffers(sc, 1, 96, 80, DXGI_FORMAT_UNKNOWN, 0) == DXGI_ERROR_INVALID_CALL, "ResizeBuffers is refused while a view of the back buffer is alive");
        ID3D11RenderTargetView_Release(v); ID3D11Texture2D_Release(bb);
        hr = IDXGISwapChain_ResizeBuffers(sc, 1, 96, 80, DXGI_FORMAT_UNKNOWN, 0);
        IDXGISwapChain_GetDesc(sc, &sd);
        CHECK(SUCCEEDED(hr) && sd.BufferDesc.Width == 96 && sd.BufferDesc.Height == 80, "ResizeBuffers to 96x80 (hr 0x%08lx, %ux%u)", (unsigned long)hr, sd.BufferDesc.Width, sd.BufferDesc.Height);
    }
    /* DXGI: device -> adapter -> factory -> adapter -> output -> modes */
    IDXGIDevice *xd = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory *fa = NULL, *fa2 = NULL; IDXGIOutput *out = NULL;
    CHECK(SUCCEEDED(ID3D11Device_QueryInterface(d, &IID_IDXGIDevice, (void **)&xd)) && xd, "ID3D11Device -> IDXGIDevice");
    if (xd) {
        CHECK(SUCCEEDED(IDXGIDevice_GetAdapter(xd, &ad)) && ad, "IDXGIDevice::GetAdapter");
        if (ad) {
            DXGI_ADAPTER_DESC desc;
            CHECK(SUCCEEDED(IDXGIAdapter_GetDesc(ad, &desc)) && desc.Description[0], "IDXGIAdapter::GetDesc");
            printf("   d3d11 adapter: %ls\n", desc.Description);
            CHECK(SUCCEEDED(IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&fa)) && fa, "IDXGIAdapter::GetParent(IDXGIFactory)");
            CHECK(SUCCEEDED(IDXGIAdapter_EnumOutputs(ad, 0, &out)) && out && IDXGIAdapter_EnumOutputs(ad, 1, &out) == DXGI_ERROR_NOT_FOUND, "one output") ;
            IDXGIAdapter_EnumOutputs(ad, 0, &out);
            if (out) {
                UINT n = 0;
                DXGI_MODE_DESC modes[16], want_mode = { 800, 600, { 0, 0 }, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0 }, best;
                hr = IDXGIOutput_GetDisplayModeList(out, DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, NULL);
                CHECK(SUCCEEDED(hr) && n >= 1 && n <= 16, "GetDisplayModeList counts %u modes", n);
                CHECK(SUCCEEDED(IDXGIOutput_GetDisplayModeList(out, DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, modes)) && modes[n - 1].Width >= 640, "GetDisplayModeList lists them (the last: %ux%u)", modes[n - 1].Width, modes[n - 1].Height);
                CHECK(SUCCEEDED(IDXGIOutput_FindClosestMatchingMode(out, &want_mode, &best, NULL)) && best.Width >= 640, "FindClosestMatchingMode(800x600) -> %ux%u", best.Width, best.Height);
                IDXGIOutput_Release(out);
            }
            if (fa) { IDXGIAdapter *a2 = NULL; CHECK(SUCCEEDED(IDXGIFactory_EnumAdapters(fa, 0, &a2)) && a2 && IDXGIFactory_EnumAdapters(fa, 1, &ad) == DXGI_ERROR_NOT_FOUND, "IDXGIFactory::EnumAdapters: one adapter"); if (a2) IDXGIAdapter_Release(a2); IDXGIFactory_Release(fa); }
            IDXGIDevice_GetAdapter(xd, &ad); if (ad) { IDXGIAdapter_Release(ad); IDXGIAdapter_Release(ad); }
        }
        IDXGIDevice_Release(xd);
    }
    hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fa2);
    CHECK(SUCCEEDED(hr) && fa2, "dxgi.dll: CreateDXGIFactory1 (hr 0x%08lx)", (unsigned long)hr);
    if (fa2) {
        IDXGISwapChain *sc2 = NULL;
        sd.BufferDesc.Width = 32; sd.BufferDesc.Height = 32;
        CHECK(SUCCEEDED(IDXGIFactory_CreateSwapChain(fa2, (IUnknown *)d, &sd, &sc2)) && sc2, "IDXGIFactory::CreateSwapChain for an existing device");
        if (sc2) IDXGISwapChain_Release(sc2);
        IDXGIFactory_Release(fa2);
    }
    /* what is not there says so */
    ID3D11GeometryShader *gs = (void *)1; ID3D11DeviceContext *def = (void *)1; ID3D11ComputeShader *cs = (void *)1; ID3D11HullShader *hs = (void *)1; ID3D11DomainShader *dsh = (void *)1;
    CHECK(d->lpVtbl->CreateGeometryShader(d, BLOB(d11_color_vs), NULL, &gs) == E_NOTIMPL && !gs, "CreateGeometryShader: E_NOTIMPL");
    CHECK(d->lpVtbl->CreateHullShader(d, BLOB(d11_color_vs), NULL, &hs) == E_NOTIMPL && !hs && d->lpVtbl->CreateDomainShader(d, BLOB(d11_color_vs), NULL, &dsh) == E_NOTIMPL && !dsh, "CreateHullShader / CreateDomainShader: E_NOTIMPL");
    CHECK(d->lpVtbl->CreateComputeShader(d, BLOB(d11_color_vs), NULL, &cs) == E_NOTIMPL && !cs, "CreateComputeShader: E_NOTIMPL");
    CHECK(ID3D11Device_CreateDeferredContext(d, 0, &def) == E_NOTIMPL && !def, "CreateDeferredContext: E_NOTIMPL");
    ID3D11PixelShader *bad = NULL;
    CHECK(FAILED(d->lpVtbl->CreatePixelShader(d, BLOB(d11_color_vs), NULL, &bad)) && !bad, "CreatePixelShader refuses vertex shader byte code");
    UINT sup = 0;
    CHECK(SUCCEEDED(ID3D11Device_CheckFormatSupport(d, DXGI_FORMAT_BC3_UNORM, &sup)) && (sup & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) && !(sup & D3D11_FORMAT_SUPPORT_RENDER_TARGET), "CheckFormatSupport(BC3): sampled, not a render target");
    CHECK(SUCCEEDED(ID3D11Device_CheckFormatSupport(d, DXGI_FORMAT_D24_UNORM_S8_UINT, &sup)) && (sup & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL), "CheckFormatSupport(D24S8): depth-stencil");
    D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS ho = { TRUE };
    CHECK(SUCCEEDED(ID3D11Device_CheckFeatureSupport(d, D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, &ho, sizeof ho)) && !ho.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x, "CheckFeatureSupport: no compute shaders");
    /* a view outlives the program's reference to its texture, and a bound view the program's reference to it */
    D3D11_TEXTURE2D_DESC t2 = { 16, 16, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    ID3D11Texture2D *tx = NULL; ID3D11RenderTargetView *tv = NULL, *back = NULL;
    ID3D11Device_CreateTexture2D(d, &t2, NULL, &tx);
    if (tx) {
        ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)tx, NULL, &tv);
        ID3D11Texture2D_Release(tx);
        ID3D11DeviceContext_OMSetRenderTargets(c, 1, &tv, NULL);
        ID3D11RenderTargetView_Release(tv);
        float blue[4] = { 0, 0, 1, 1 };
        ID3D11DeviceContext_OMGetRenderTargets(c, 1, &back, NULL);
        CHECK(back == tv, "OMGetRenderTargets returns the view that is bound though the program released it");
        if (back) { ID3D11DeviceContext_ClearRenderTargetView(c, back, blue); ID3D11RenderTargetView_Release(back); }
    }
    ID3D11DeviceContext_ClearState(c);
    IDXGISwapChain_Release(sc);
    ID3D11DeviceContext_Release(c);
    CHECK(ID3D11Device_Release(d) == 0, "the device is destroyed by its last Release (nothing leaked a reference)");
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: d3d11scenes OUTDIR [NAME...]\n"); return 2; }
    make_cube();
    if (argc == 2) { api_checks(); printf("%s d3d11 api: %d of %d checks passed\n", failures ? "FAIL" : "PASS", checks - failures, checks); }
    for (size_t i = 0; i < sizeof scenes / sizeof scenes[0]; i++) {
        int want = argc == 2;
        for (int a = 2; a < argc; a++) if (!strcmp(argv[a], scenes[i].name)) want = 1;
        if (!want) continue;
        /* a fresh device per scene: default state, and creation / destruction get exercised */
        D3D_FEATURE_LEVEL level;
        HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, &level, &ctx);
        if (FAILED(hr)) { printf("FAIL d3d11 scene %s: D3D11CreateDevice 0x%08lx\n", scenes[i].name, (unsigned long)hr); failures++; continue; }
        D3D11_TEXTURE2D_DESC td = { SW, SH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
        D3D11_TEXTURE2D_DESC dd = { SW, SH, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 };
        D3D11_TEXTURE2D_DESC sd = { SW, SH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
        ID3D11Texture2D *staging = NULL;
        CHK(ID3D11Device_CreateTexture2D(dev, &td, NULL, &rt_tex), "CreateTexture2D(target)"); CHK(ID3D11Device_CreateTexture2D(dev, &dd, NULL, &ds_tex), "CreateTexture2D(depth)");
        CHK(ID3D11Device_CreateTexture2D(dev, &sd, NULL, &staging), "CreateTexture2D(staging)");
        CHK(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)rt_tex, NULL, &rtv), "CreateRenderTargetView"); CHK(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)ds_tex, NULL, &dsv), "CreateDepthStencilView");
        int before = failures;
        if (rtv && dsv && staging) {
            scenes[i].fn();
            D3D11_MAPPED_SUBRESOURCE m;
            ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)rt_tex);
            CHK(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &m), "Map(staging, READ)");
            unsigned char *rgb = malloc(SW * SH * 3);
            for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) memcpy(rgb + (y * SW + x) * 3, (const unsigned char *)m.pData + y * m.RowPitch + x * 4, 3);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
            char path[600];
            snprintf(path, sizeof path, "%s/%s.ppm", argv[1], scenes[i].name);
            if (!write_ppm(path, rgb, SW, SH)) failures++;
            free(rgb);
        }
        ID3D11DeviceContext_ClearState(ctx);
        REL(rtv); REL(dsv); REL(rt_tex); REL(ds_tex); REL(staging);
        ID3D11DeviceContext_Release(ctx);
        ULONG left = ID3D11Device_Release(dev);
        if (left) { printf("FAIL d3d11 scene %s: %lu references to the device are left\n", scenes[i].name, (unsigned long)left); failures++; }
        printf("%s d3d11 scene %s rendered\n", failures == before ? "PASS" : "FAIL", scenes[i].name);
        rtv = NULL; dsv = NULL; rt_tex = ds_tex = NULL;
    }
    return failures ? 1 : 0;
}
