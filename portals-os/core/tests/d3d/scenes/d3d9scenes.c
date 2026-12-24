/*
 * d3d9scenes.c - Direct3D 9 scenes for the host harness: a Windows program
 * that renders each scene into a 256x256 back buffer with our d3d9.dll (no
 * window needed), reads it back with GetRenderTargetData and writes
 * OUTDIR/NAME.ppm. tests/d3d/run.sh runs it under Wine with d3d9.dll as a
 * native override, and compares the images with glref.c's (the same scenes
 * through OpenGL: Portals GL and Mesa).
 *
 *   d3d9scenes OUTDIR [NAME...]
 */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include "common.h"
#include "../shaders/gen/blobs.h"

static IDirect3D9 *d3d;
static IDirect3DDevice9 *dev;
static int failures;
#define CHK(hr, what) do { HRESULT h_ = (hr); if (FAILED(h_)) { printf("FAIL d3d9 scene: %s: 0x%08lx\n", what, (unsigned long)h_); failures++; } } while (0)
#define RS(s, v) IDirect3DDevice9_SetRenderState(dev, s, v)
#define TSS(st, s, v) IDirect3DDevice9_SetTextureStageState(dev, st, s, v)
#define SS(st, s, v) IDirect3DDevice9_SetSamplerState(dev, st, s, v)
static DWORD FtoDW(float f) { DWORD d; memcpy(&d, &f, 4); return d; }
#define D3DCOLOR_F(r, g, b, a) D3DCOLOR_ARGB((int)((a) * 255.0f + 0.5f), (int)((r) * 255.0f + 0.5f), (int)((g) * 255.0f + 0.5f), (int)((b) * 255.0f + 0.5f))

static IDirect3DTexture9 *make_texture(unsigned (*fn)(int, int, int), int size, int mips)
{
    IDirect3DTexture9 *t = NULL;
    int levels = 1;
    if (mips) for (int s = size; s > 1; s >>= 1) levels++;
    CHK(IDirect3DDevice9_CreateTexture(dev, size, size, levels, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, NULL), "CreateTexture");
    for (int l = 0; l < levels && t; l++) {
        D3DLOCKED_RECT lr;
        int s = size >> l;
        unsigned *px = tex_level(fn, size, l);
        CHK(IDirect3DTexture9_LockRect(t, l, &lr, NULL, 0), "LockRect");
        for (int y = 0; y < s; y++) memcpy((char *)lr.pBits + y * lr.Pitch, px + y * s, (size_t)s * 4);
        IDirect3DTexture9_UnlockRect(t, l);
        free(px);
    }
    return t;
}
static void set_camera(float t, float aspect)
{
    float world[16], view[16], proj[16];
    scene_world(world, t); scene_camera(view); proj_d3d(proj, 45.0f, aspect, 1.0f, 50.0f);
    IDirect3DDevice9_SetTransform(dev, D3DTS_WORLD, (D3DMATRIX *)world);
    IDirect3DDevice9_SetTransform(dev, D3DTS_VIEW, (D3DMATRIX *)view);
    IDirect3DDevice9_SetTransform(dev, D3DTS_PROJECTION, (D3DMATRIX *)proj);
}
static void begin(void)
{
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCOLOR_F(CLEAR_RGB[0], CLEAR_RGB[1], CLEAR_RGB[2], 1), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    RS(D3DRS_CULLMODE, D3DCULL_CW);              /* right-handed scenes: counter-clockwise is the front */
}
static void draw_cube(void)
{
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
    CHK(IDirect3DDevice9_DrawIndexedPrimitiveUP(dev, D3DPT_TRIANGLELIST, 0, 24, 12, cube_i, D3DFMT_INDEX16, cube_v, sizeof(cube_vertex)), "DrawIndexedPrimitiveUP");
}
static void lit_material(void)
{
    D3DLIGHT9 l;
    D3DMATERIAL9 m;
    memset(&l, 0, sizeof l); memset(&m, 0, sizeof m);
    l.Type = D3DLIGHT_DIRECTIONAL; l.Diffuse.r = l.Diffuse.g = l.Diffuse.b = l.Diffuse.a = 1; l.Specular.r = l.Specular.g = l.Specular.b = 0.6f; l.Specular.a = 1;
    l.Direction.x = LIGHT_DIR[0]; l.Direction.y = LIGHT_DIR[1]; l.Direction.z = LIGHT_DIR[2];
    IDirect3DDevice9_SetLight(dev, 0, &l); IDirect3DDevice9_LightEnable(dev, 0, TRUE);
    m.Diffuse.r = m.Diffuse.g = m.Diffuse.b = m.Diffuse.a = 1; m.Ambient = m.Diffuse; m.Specular.r = m.Specular.g = m.Specular.b = 0.6f; m.Specular.a = 1; m.Power = 40;
    IDirect3DDevice9_SetMaterial(dev, &m);
    RS(D3DRS_LIGHTING, TRUE); RS(D3DRS_AMBIENT, D3DCOLOR_F(0.25f, 0.25f, 0.25f, 1)); RS(D3DRS_SPECULARENABLE, TRUE); RS(D3DRS_LOCALVIEWER, TRUE);
}

/* 1. the classic: a lit, textured, mipmapped cube through the fixed-function pipeline */
static void scene_ff_cube(void)
{
    IDirect3DTexture9 *t = make_texture(tex_checker, 64, 1);
    begin();
    set_camera(0, 1.0f);
    lit_material();
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t);
    SS(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    draw_cube();
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    if (t) IDirect3DTexture9_Release(t);
}

/* 2. pre-transformed vertices, vertex colours, alpha blending, alpha test, scissor, stencil, linear vertex fog */
typedef struct { float x, y, z, rhw; D3DCOLOR c; float u, v; } tl_vertex;
typedef struct { float x, y, z; D3DCOLOR c; } col_vertex;
static void quad_tl(float x0, float y0, float x1, float y1, float z, D3DCOLOR c0, D3DCOLOR c1)
{
    /* edges on pixel boundaries (k - 0.5 in Direct3D 9), so the fill rule has nothing to decide: see glref.c */
    x0 -= 0.5f; y0 -= 0.5f; x1 -= 0.5f; y1 -= 0.5f;
    tl_vertex v[4] = { { x0, y0, z, 1, c0, 0, 0 }, { x1, y0, z, 1, c1, 1, 0 }, { x0, y1, z, 1, c0, 0, 1 }, { x1, y1, z, 1, c1, 1, 1 } };
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    CHK(IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof v[0]), "DrawPrimitiveUP");
}
static void scene_ff_states(void)
{
    IDirect3DTexture9 *t = make_texture(tex_dots, 64, 0);
    begin();
    RS(D3DRS_LIGHTING, FALSE); RS(D3DRS_CULLMODE, D3DCULL_NONE); RS(D3DRS_ZENABLE, FALSE);
    /* a gradient background quad, then a blended one over it */
    quad_tl(16, 16, 240, 112, 0.5f, D3DCOLOR_ARGB(255, 30, 60, 200), D3DCOLOR_ARGB(255, 220, 200, 40));
    RS(D3DRS_ALPHABLENDENABLE, TRUE); RS(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); RS(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    quad_tl(64, 40, 200, 150, 0.5f, D3DCOLOR_ARGB(128, 255, 40, 40), D3DCOLOR_ARGB(200, 40, 255, 80));
    RS(D3DRS_ALPHABLENDENABLE, FALSE);
    /* alpha-tested texture: only the discs */
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t);
    TSS(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); TSS(0, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1); TSS(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    RS(D3DRS_ALPHATESTENABLE, TRUE); RS(D3DRS_ALPHAREF, 128); RS(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    quad_tl(20, 130, 148, 240, 0.5f, 0xFFFFFFFF, 0xFFFFFFFF);
    RS(D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    TSS(0, D3DTSS_COLOROP, D3DTOP_MODULATE); TSS(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    /* stencil: a mask quad without colour, then a quad drawn only inside it; scissored */
    RECT sc = { 150, 120, 236, 236 };
    IDirect3DDevice9_SetScissorRect(dev, &sc); RS(D3DRS_SCISSORTESTENABLE, TRUE);
    RS(D3DRS_STENCILENABLE, TRUE); RS(D3DRS_STENCILFUNC, D3DCMP_ALWAYS); RS(D3DRS_STENCILREF, 1); RS(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE); RS(D3DRS_COLORWRITEENABLE, 0);
    quad_tl(170, 100, 250, 200, 0.5f, 0, 0);
    RS(D3DRS_COLORWRITEENABLE, 15); RS(D3DRS_STENCILFUNC, D3DCMP_EQUAL); RS(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    quad_tl(140, 140, 256, 256, 0.5f, D3DCOLOR_ARGB(255, 250, 250, 250), D3DCOLOR_ARGB(255, 90, 200, 250));
    RS(D3DRS_STENCILENABLE, FALSE); RS(D3DRS_SCISSORTESTENABLE, FALSE);
    /* a strip of transformed, coloured quads receding into linear vertex fog */
    float view[16], proj[16], world[16];
    m_identity(world); m_lookat(view, 0, 0.6f, 3.0f, 0, 0, -4); proj_d3d(proj, 45.0f, 1.0f, 0.5f, 40.0f);
    IDirect3DDevice9_SetTransform(dev, D3DTS_WORLD, (D3DMATRIX *)world); IDirect3DDevice9_SetTransform(dev, D3DTS_VIEW, (D3DMATRIX *)view); IDirect3DDevice9_SetTransform(dev, D3DTS_PROJECTION, (D3DMATRIX *)proj);
    RS(D3DRS_ZENABLE, TRUE); RS(D3DRS_FOGENABLE, TRUE); RS(D3DRS_FOGCOLOR, D3DCOLOR_F(CLEAR_RGB[0], CLEAR_RGB[1], CLEAR_RGB[2], 1));
    RS(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR); RS(D3DRS_FOGSTART, FtoDW(2.0f)); RS(D3DRS_FOGEND, FtoDW(14.0f));
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZ | D3DFVF_DIFFUSE);
    for (int i = 0; i < 6; i++) {
        float z = -(float)i * 2.0f, x = -1.6f + (float)i * 0.25f;
        D3DCOLOR c = D3DCOLOR_ARGB(255, 255 - i * 30, 120 + i * 20, 60);
        col_vertex v[4] = { { x, -0.9f, z, c }, { x + 0.7f, -0.9f, z, c }, { x, -0.2f, z, c }, { x + 0.7f, -0.2f, z, c } };
        CHK(IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof v[0]), "DrawPrimitiveUP");
    }
    RS(D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_EndScene(dev);
    if (t) IDirect3DTexture9_Release(t);
}

/* 3. two texture stages: modulate with the lit colour, then add a second texture whose coordinates go through a texture matrix */
static void scene_ff_multitex(void)
{
    IDirect3DTexture9 *a = make_texture(tex_checker, 64, 1), *b = make_texture(tex_dots, 64, 0);
    float tm[16];
    begin();
    set_camera(30, 1.0f);
    lit_material(); RS(D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)a); IDirect3DDevice9_SetTexture(dev, 1, (IDirect3DBaseTexture9 *)b);
    SS(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    SS(1, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(1, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    TSS(0, D3DTSS_COLOROP, D3DTOP_MODULATE); TSS(0, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    TSS(1, D3DTSS_COLOROP, D3DTOP_ADD); TSS(1, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(1, D3DTSS_COLORARG2, D3DTA_CURRENT);
    TSS(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2); TSS(1, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
    TSS(1, D3DTSS_TEXCOORDINDEX, 0); TSS(1, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
    m_scale(tm, 2, 2, 1);
    IDirect3DDevice9_SetTransform(dev, D3DTS_TEXTURE1, (D3DMATRIX *)tm);
    draw_cube();
    IDirect3DDevice9_EndScene(dev);
    TSS(1, D3DTSS_COLOROP, D3DTOP_DISABLE); TSS(1, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    IDirect3DDevice9_SetTexture(dev, 0, NULL); IDirect3DDevice9_SetTexture(dev, 1, NULL);
    if (a) IDirect3DTexture9_Release(a);
    if (b) IDirect3DTexture9_Release(b);
}

/* 4. shaders: per-pixel Phong with a texture (vs_3_0 + ps_3_0 compiled from shaders/phong9.hlsl) */
static void shader_cube(const DWORD *vs_code, const DWORD *ps_code, float t)
{
    IDirect3DVertexShader9 *vs = NULL; IDirect3DPixelShader9 *ps = NULL;
    IDirect3DVertexDeclaration9 *decl = NULL;
    static const D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 12, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_NORMAL, 0 },
                                            { 0, 24, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END() };
    IDirect3DTexture9 *tex = make_texture(tex_checker, 64, 1);
    CHK(IDirect3DDevice9_CreateVertexShader(dev, vs_code, &vs), "CreateVertexShader");
    CHK(IDirect3DDevice9_CreatePixelShader(dev, ps_code, &ps), "CreatePixelShader");
    CHK(IDirect3DDevice9_CreateVertexDeclaration(dev, el, &decl), "CreateVertexDeclaration");
    float world[16], view[16], proj[16], wvp[16];
    scene_world(world, t); scene_camera(view); proj_d3d(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    m_mul(world, view, wvp); m_mul(wvp, proj, wvp);
    /* the HLSL uses mul(vector, matrix) with float4x4 constants: column-major packing wants the transpose */
    float wvp_t[16], world_t[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) { wvp_t[i * 4 + j] = wvp[j * 4 + i]; world_t[i * 4 + j] = world[j * 4 + i]; }
    float light[4] = { LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0 }, eye[4] = { 2.2f, 1.8f, 3.5f, 1 }, tint[4] = { 1.0f, 0.9f, 0.8f, 1 };
    IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, wvp_t, 4); IDirect3DDevice9_SetVertexShaderConstantF(dev, 4, world_t, 4);
    IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, light, 1); IDirect3DDevice9_SetPixelShaderConstantF(dev, 1, eye, 1); IDirect3DDevice9_SetPixelShaderConstantF(dev, 2, tint, 1);
    IDirect3DDevice9_SetVertexShader(dev, vs); IDirect3DDevice9_SetPixelShader(dev, ps); IDirect3DDevice9_SetVertexDeclaration(dev, decl);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
    SS(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    CHK(IDirect3DDevice9_DrawIndexedPrimitiveUP(dev, D3DPT_TRIANGLELIST, 0, 24, 12, cube_i, D3DFMT_INDEX16, cube_v, sizeof(cube_vertex)), "DrawIndexedPrimitiveUP");
    IDirect3DDevice9_SetVertexShader(dev, NULL); IDirect3DDevice9_SetPixelShader(dev, NULL); IDirect3DDevice9_SetTexture(dev, 0, NULL);
    if (vs) IDirect3DVertexShader9_Release(vs);
    if (ps) IDirect3DPixelShader9_Release(ps);
    if (decl) IDirect3DVertexDeclaration9_Release(decl);
    if (tex) IDirect3DTexture9_Release(tex);
}
static void scene_shader_sm3(void) { begin(); shader_cube((const DWORD *)phong9_vs3, (const DWORD *)phong9_ps3, 0); IDirect3DDevice9_EndScene(dev); }
static void scene_shader_sm2(void) { begin(); shader_cube((const DWORD *)phong9_vs2, (const DWORD *)phong9_ps2, 50); IDirect3DDevice9_EndScene(dev); }

/* 5. render to a texture (its own depth buffer), use it on a quad, StretchRect it into a corner */
static void scene_rt(void)
{
    IDirect3DTexture9 *rt = NULL; IDirect3DSurface9 *rts = NULL, *ds = NULL, *back = NULL, *oldds = NULL;
    IDirect3DTexture9 *t = make_texture(tex_checker, 64, 1);
    CHK(IDirect3DDevice9_CreateTexture(dev, 128, 128, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rt, NULL), "CreateTexture(render target)");
    CHK(IDirect3DDevice9_CreateDepthStencilSurface(dev, 128, 128, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &ds, NULL), "CreateDepthStencilSurface");
    if (!rt || !ds) return;
    IDirect3DTexture9_GetSurfaceLevel(rt, 0, &rts);
    IDirect3DDevice9_GetRenderTarget(dev, 0, &back); IDirect3DDevice9_GetDepthStencilSurface(dev, &oldds);
    CHK(IDirect3DDevice9_SetRenderTarget(dev, 0, rts), "SetRenderTarget"); CHK(IDirect3DDevice9_SetDepthStencilSurface(dev, ds), "SetDepthStencilSurface");
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_ARGB(255, 20, 50, 90), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    RS(D3DRS_CULLMODE, D3DCULL_CW);
    set_camera(70, 1.0f);
    lit_material();
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)t);
    SS(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    draw_cube();
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_SetRenderTarget(dev, 0, back); IDirect3DDevice9_SetDepthStencilSurface(dev, oldds);
    begin();
    RS(D3DRS_LIGHTING, FALSE); RS(D3DRS_CULLMODE, D3DCULL_NONE); RS(D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)rt);
    SS(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE); SS(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); SS(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    TSS(0, D3DTSS_COLOROP, D3DTOP_MODULATE); TSS(0, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    {
        /* a quad in perspective, the render target on it */
        float world[16], view[16], proj[16];
        m_rot(world, -35, 0, 1, 0); m_lookat(view, 0, 0.4f, 3.2f, 0, 0, 0); proj_d3d(proj, 45.0f, 1.0f, 1.0f, 50.0f);
        IDirect3DDevice9_SetTransform(dev, D3DTS_WORLD, (D3DMATRIX *)world); IDirect3DDevice9_SetTransform(dev, D3DTS_VIEW, (D3DMATRIX *)view); IDirect3DDevice9_SetTransform(dev, D3DTS_PROJECTION, (D3DMATRIX *)proj);
        struct { float x, y, z; D3DCOLOR c; float u, v; } v[4] = { { -1, 1, 0, 0xFFFFFFFF, 0, 0 }, { 1, 1, 0, 0xFFFFC0C0, 1, 0 }, { -1, -1, 0, 0xFFFFFFFF, 0, 1 }, { 1, -1, 0, 0xFFC0FFC0, 1, 1 } };
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1);
        CHK(IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof v[0]), "DrawPrimitiveUP");
    }
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    SS(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); SS(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
    RECT dst = { 176, 8, 248, 80 }, src = { 16, 16, 112, 112 }, fill = { 8, 8, 40, 24 };
    CHK(IDirect3DDevice9_StretchRect(dev, rts, &src, back, &dst, D3DTEXF_LINEAR), "StretchRect");
    CHK(IDirect3DDevice9_ColorFill(dev, back, &fill, D3DCOLOR_ARGB(255, 240, 200, 20)), "ColorFill");
    if (rts) IDirect3DSurface9_Release(rts);
    if (back) IDirect3DSurface9_Release(back);
    if (oldds) IDirect3DSurface9_Release(oldds);
    IDirect3DSurface9_Release(ds); IDirect3DTexture9_Release(rt);
    if (t) IDirect3DTexture9_Release(t);
}

/* 6. compressed textures: DXT1 and DXT5 (alpha blended), filled through LockRect, on pre-transformed quads */
static IDirect3DTexture9 *dxt_texture(unsigned (*fn)(int, int, int), int size, int kind)
{
    IDirect3DTexture9 *t = NULL;
    D3DLOCKED_RECT lr;
    unsigned char *blocks = bc_encode(fn, size, kind);
    int bpb = kind == 1 ? 8 : 16;
    CHK(IDirect3DDevice9_CreateTexture(dev, size, size, 1, 0, kind == 1 ? D3DFMT_DXT1 : D3DFMT_DXT5, D3DPOOL_MANAGED, &t, NULL), "CreateTexture(DXT)");
    if (t && SUCCEEDED(IDirect3DTexture9_LockRect(t, 0, &lr, NULL, 0))) {
        if (lr.Pitch < size / 4 * bpb) { printf("FAIL d3d9 scene: a DXT lock has pitch %d\n", (int)lr.Pitch); failures++; }
        for (int y = 0; y < size / 4; y++) memcpy((char *)lr.pBits + y * lr.Pitch, blocks + (size_t)y * (size / 4) * bpb, (size_t)(size / 4) * bpb);
        IDirect3DTexture9_UnlockRect(t, 0);
    }
    free(blocks);
    return t;
}
static void scene_ff_dxt(void)
{
    IDirect3DTexture9 *a = dxt_texture(tex_checker, 64, 1), *b = dxt_texture(tex_dots, 64, 5);
    begin();
    RS(D3DRS_LIGHTING, FALSE); RS(D3DRS_CULLMODE, D3DCULL_NONE); RS(D3DRS_ZENABLE, FALSE);
    quad_tl(16, 16, 240, 240, 0.5f, D3DCOLOR_ARGB(255, 60, 90, 160), D3DCOLOR_ARGB(255, 160, 90, 60));
    SS(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); SS(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    SS(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); SS(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    TSS(0, D3DTSS_COLOROP, D3DTOP_MODULATE); TSS(0, D3DTSS_COLORARG1, D3DTA_TEXTURE); TSS(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    TSS(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE); TSS(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE); TSS(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)a);
    quad_tl(24, 24, 152, 152, 0.5f, 0xFFFFFFFF, 0xFFFFFFFF);
    RS(D3DRS_ALPHABLENDENABLE, TRUE); RS(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); RS(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)b);
    quad_tl(96, 96, 232, 232, 0.5f, 0xFFFFFFFF, 0xFFFFC0C0);
    RS(D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_SetTexture(dev, 0, NULL);
    if (a) IDirect3DTexture9_Release(a);
    if (b) IDirect3DTexture9_Release(b);
}

static const struct { const char *name; void (*fn)(void); } scenes[] = {
    { "ff_cube", scene_ff_cube }, { "ff_states", scene_ff_states }, { "ff_multitex", scene_ff_multitex },
    { "shader_sm3", scene_shader_sm3 }, { "shader_sm2", scene_shader_sm2 }, { "rt", scene_rt }, { "ff_dxt", scene_ff_dxt },
};

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: d3d9scenes OUTDIR [NAME...]\n"); return 2; }
    make_cube();
    d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) { printf("FAIL d3d9 scenes: Direct3DCreate9\n"); return 1; }
    D3DADAPTER_IDENTIFIER9 id;
    IDirect3D9_GetAdapterIdentifier(d3d, 0, 0, &id);
    printf("   d3d9 adapter: %s\n", id.Description);
    for (size_t i = 0; i < sizeof scenes / sizeof scenes[0]; i++) {
        int want = argc == 2;
        for (int a = 2; a < argc; a++) if (!strcmp(argv[a], scenes[i].name)) want = 1;
        if (!want) continue;
        /* a fresh device per scene: default state, and device creation / destruction get exercised */
        D3DPRESENT_PARAMETERS pp;
        memset(&pp, 0, sizeof pp);
        pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.BackBufferWidth = SW; pp.BackBufferHeight = SH; pp.BackBufferFormat = D3DFMT_X8R8G8B8;
        pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
        HRESULT hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, NULL, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr)) { printf("FAIL d3d9 scene %s: CreateDevice 0x%08lx\n", scenes[i].name, (unsigned long)hr); failures++; continue; }
        int before = failures;
        scenes[i].fn();
        IDirect3DSurface9 *back = NULL, *sys = NULL;
        D3DLOCKED_RECT lr;
        CHK(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back), "GetBackBuffer");
        CHK(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, SW, SH, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL), "CreateOffscreenPlainSurface");
        if (back && sys) {
            CHK(IDirect3DDevice9_GetRenderTargetData(dev, back, sys), "GetRenderTargetData");
            CHK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY), "LockRect");
            unsigned char *rgb = malloc(SW * SH * 3);
            for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) {
                const unsigned char *p = (const unsigned char *)lr.pBits + y * lr.Pitch + x * 4;
                rgb[(y * SW + x) * 3] = p[2]; rgb[(y * SW + x) * 3 + 1] = p[1]; rgb[(y * SW + x) * 3 + 2] = p[0];
            }
            IDirect3DSurface9_UnlockRect(sys);
            char path[600];
            snprintf(path, sizeof path, "%s/%s.ppm", argv[1], scenes[i].name);
            if (!write_ppm(path, rgb, SW, SH)) failures++;
            free(rgb);
        }
        if (back) IDirect3DSurface9_Release(back);
        if (sys) IDirect3DSurface9_Release(sys);
        CHK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL), "Present");
        ULONG left = IDirect3DDevice9_Release(dev);
        if (left) { printf("FAIL d3d9 scene %s: the device still has %lu references after the scene released everything\n", scenes[i].name, left); failures++; }
        printf("%s d3d9 scene %s rendered\n", failures == before ? "PASS" : "FAIL", scenes[i].name);
    }
    IDirect3D9_Release(d3d);
    return failures ? 1 : 0;
}
