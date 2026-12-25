/*
 * d3d11_priv.h - internals of Portals' d3d11.dll: a Direct3D 11 front end
 * (device + immediate context) and the DXGI objects (../dxgi/dxgi_impl.c) on
 * the driver interface of win32/opengl/src/drv.h - the pipeline opengl32.dll
 * and d3d9.dll use: shader IR (DXBC is translated by dxbc_ir.c), the
 * software rasteriser with its JIT, or a GPU backend later. See README.md.
 *
 * Conventions that map Direct3D 11 onto the driver (as in d3d9.dll):
 *   - every image is stored top row first, so the viewport transform flips
 *     y (vp_h < 0); pixel centres are at .5 as in OpenGL (Direct3D 10+), so
 *     there is no half-pixel offset;
 *   - clip space z is [0, w] (clip_z01), flat shading takes the first vertex
 *     (flat_first), clockwise is the front face unless the rasteriser state
 *     says FrontCounterClockwise;
 *   - the driver has two image formats: BGRA8 and D24S8. Every colour
 *     DXGI_FORMAT we accept is converted to BGRA8 when it is written
 *     (UpdateSubresource, Unmap, initial data) and back when it is read
 *     (Map); depth formats become D24S8. Float formats lose their range.
 */
#ifndef PORTALS_D3D11_PRIV_H
#define PORTALS_D3D11_PRIV_H

#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include "drv.h"
#include "ir_build.h"
#include "dxbc_ir.h"
#include "glenums.h"
#include "winchain.h"

typedef struct d3d11_device d3d11_device;

/* ---- formats (d3d11_fmt.c) ---- */
enum { FK_NONE, FK_BGRA, FK_BGRX, FK_RGBA, FK_R8, FK_A8, FK_RG8, FK_BC1, FK_BC2, FK_BC3, FK_RGBA32F, FK_RGBA16F, FK_R32F, FK_R16F, FK_RG16F, FK_RG32F, FK_RGBA16, FK_R16,
       FK_RGB10A2, FK_B5G6R5, FK_B5G5R5A1,
       FK_D24S8, FK_D32F, FK_D16 };
typedef struct d3d11_fmt { u8 kind, bpp /* bytes per pixel; block formats: per 4x4 block */, depth, block, lossy; } d3d11_fmt;
const d3d11_fmt *d3d11_format(DXGI_FORMAT f);                    /* NULL: not supported */
UINT d3d11_pitch(const d3d11_fmt *fi, UINT w);
UINT d3d11_rows(const d3d11_fmt *fi, UINT h);
void d3d11_to_image(const d3d11_fmt *fi, const u8 *src, UINT pitch, u32 *dst, UINT w, UINT h);     /* -> BGRA8 / D24S8 */
void d3d11_from_image(const d3d11_fmt *fi, const u32 *src, u8 *dst, UINT pitch, UINT w, UINT h);

/* ---- objects: every ID3D11DeviceChild starts like this ---- */
enum { K_BUFFER, K_TEX2D, K_SRV, K_RTV, K_DSV, K_SAMPLER, K_BLEND, K_DEPTHSTENCIL, K_RASTERIZER, K_LAYOUT, K_VS, K_PS, K_QUERY, K_COUNT };
typedef struct d3d_obj {
    void *const *vtbl;
    LONG ref, bind;                          /* the application's references; uses inside the library (d3d11_obj.c) */
    int kind;
    d3d11_device *dev;
    void (*destroy)(struct d3d_obj *o);      /* its own storage; the object itself is freed by the caller */
} d3d_obj;

typedef struct d3d11_buffer { d3d_obj o; D3D11_BUFFER_DESC desc; u8 *data; int mapped; } d3d11_buffer;

#define D3D11_MAX_SUB (6 * PGL_MAX_LEVELS)
typedef struct d3d11_tex2d {
    d3d_obj o;
    D3D11_TEXTURE2D_DESC desc;
    const d3d11_fmt *fi;
    int cube, nsub;
    drv_image *img[D3D11_MAX_SUB];           /* subresource = mip + slice * MipLevels */
    int img_borrowed;                        /* img[0] is a swap chain's buffer (winchain.h) */
    drv_texture *drv;                        /* for sampling: created with the first shader resource view */
    u8 *map_mem[D3D11_MAX_SUB]; UINT map_pitch[D3D11_MAX_SUB]; u8 map_write[D3D11_MAX_SUB];
    struct { void *const *vtbl; struct d3d11_tex2d *tex; int mapped; } surface;      /* its IDXGISurface1 face (../dxgi/dxgi_impl.c) */
} d3d11_tex2d;

typedef struct d3d11_view {                  /* SRV, RTV, DSV */
    d3d_obj o;
    d3d_obj *res; d3d11_tex2d *tex;
    union { D3D11_SHADER_RESOURCE_VIEW_DESC srv; D3D11_RENDER_TARGET_VIEW_DESC rtv; D3D11_DEPTH_STENCIL_VIEW_DESC dsv; } desc;
    int mip, slice, levels;                  /* SRV: most detailed mip and count; RTV / DSV: the subresource */
} d3d11_view;

typedef struct d3d11_state {                 /* sampler, blend, depth-stencil, rasterizer */
    d3d_obj o;
    union { D3D11_SAMPLER_DESC samp; D3D11_BLEND_DESC blend; D3D11_DEPTH_STENCIL_DESC ds; D3D11_RASTERIZER_DESC rs; } desc;
} d3d11_state;

typedef struct d3d11_layout { d3d_obj o; D3D11_INPUT_ELEMENT_DESC el[32]; char names[32][32]; UINT nel; } d3d11_layout;
typedef struct d3d11_shader { d3d_obj o; int id; dxbc_shader tr; } d3d11_shader;
typedef struct d3d11_query { d3d_obj o; D3D11_QUERY_DESC desc; } d3d11_query;

/* ---- the pipeline state of the immediate context ---- */
#define D3D11_CB_SLOTS 14
#define D3D11_SRV_SLOTS 32
#define D3D11_SAMP_SLOTS 16
#define D3D11_VB_SLOTS 16
typedef struct d3d11_stage { d3d11_shader *sh; d3d11_buffer *cb[D3D11_CB_SLOTS]; d3d11_view *srv[D3D11_SRV_SLOTS]; d3d11_state *samp[D3D11_SAMP_SLOTS]; } d3d11_stage;
typedef struct d3d11_pipeline {
    d3d11_stage vs, ps;
    d3d11_layout *layout;
    struct { d3d11_buffer *b; UINT stride, offset; } vb[D3D11_VB_SLOTS];
    d3d11_buffer *ib; DXGI_FORMAT ib_fmt; UINT ib_offset;
    D3D11_PRIMITIVE_TOPOLOGY topology;
    d3d11_view *rtv[8], *dsv;
    d3d11_state *blend, *ds, *rs;
    float blend_factor[4]; UINT sample_mask, stencil_ref;
    D3D11_VIEWPORT vp[16]; UINT nvp;
    D3D11_RECT scissor[16]; UINT nscissor;
} d3d11_pipeline;

typedef struct d3d11_prog { int used, vs_id, ps_id; u32 stamp; glsl_program *gp; drv_program *dp; int ps_base; } d3d11_prog;
#define D3D11_PROG_CACHE 64

typedef struct d3d11_context { ID3D11DeviceContextVtbl *vtbl; d3d11_device *dev; } d3d11_context;
typedef struct dxgi_device_iface { void *const *vtbl; d3d11_device *dev; } dxgi_device_iface;

struct d3d11_device {
    ID3D11DeviceVtbl *vtbl;
    LONG ref;                                /* the device's and the immediate context's references */
    d3d11_context ctx;
    dxgi_device_iface dxgi;                  /* IDXGIDevice1 (../dxgi/dxgi_impl.c) */
    IUnknown *adapter;                       /* IDXGIAdapter1, referenced */
    pgl_driver *drv;
    D3D_FEATURE_LEVEL level; UINT flags;
    d3d11_pipeline st;
    d3d11_prog progs[D3D11_PROG_CACHE]; u32 prog_stamp; int shader_ids;
    /* scratch for draws */
    float (*attr_buf)[4]; size_t attr_cap;
    u32 *idx_buf; size_t idx_cap;
    float (*uniforms)[4]; int uniform_cap;
    CRITICAL_SECTION lock;
    u64 draws, frames;
};

static inline d3d11_device *dev_of(ID3D11Device *i) { return (d3d11_device *)i; }
#define LOCK(d) EnterCriticalSection(&(d)->lock)
#define UNLOCK(d) LeaveCriticalSection(&(d)->lock)

/* d3d11_obj.c */
void   *d3d11_obj_new(d3d11_device *dev, int kind, size_t size, void *const *vtbl, void (*destroy)(d3d_obj *));
void    d3d11_bind_ref(d3d_obj *o);
void    d3d11_bind_unref(d3d_obj *o);
ULONG   d3d11_dev_addref(d3d11_device *d);
ULONG   d3d11_dev_release(d3d11_device *d);
HRESULT d3d11_tex2d_create(d3d11_device *dev, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init, pgl_winchain *chain, d3d11_tex2d **out);
void    d3d11_tex_dims(const d3d11_tex2d *t, int sub, UINT *w, UINT *h);
void    d3d11_init_device_vtbl(ID3D11DeviceVtbl *v);
HRESULT d3d11_device_create(IUnknown *adapter, UINT flags, D3D_FEATURE_LEVEL level, d3d11_device **out);
void    d3d11_progs_flush(d3d11_device *dev, int shader_id);
void    d3d11_trace(const char *fmt, ...);
extern const GUID IID_PortalsD3D11Object;
/* d3d11_ctx.c */
void    d3d11_init_context_vtbl(ID3D11DeviceContextVtbl *v);
void    d3d11_pipeline_release(d3d11_device *dev);
/* ../dxgi/dxgi_impl.c */
extern void *const dxgi_device_vtbl[], *const dxgi_surface_vtbl[];
HRESULT dxgi_factory_create(REFIID iid, void **out);
HRESULT dxgi_default_adapter(IUnknown **out);
HRESULT dxgi_swapchain_create(IUnknown *factory, d3d11_device *dev, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out);
#endif
