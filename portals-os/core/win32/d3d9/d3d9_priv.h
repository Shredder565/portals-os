/*
 * d3d9_priv.h - internals of Portals' d3d9.dll: a Direct3D 9 front end on
 * the driver interface of win32/opengl/src/drv.h (the same pipeline
 * opengl32.dll uses: shader IR, the software rasteriser with its JIT, or
 * a GPU backend later). See README.md.
 *
 * Conventions that map Direct3D onto the driver:
 *   - every image is stored top row first (row 0 = the top line), so a
 *     texture's v = 0 is row 0 and render targets need no flip to be
 *     sampled or presented; the viewport transform flips y instead
 *     (vp_h < 0) and puts pixel centres at integer coordinates (+0.5);
 *   - clip space z is [0, w] (pgl_draw_state.clip_z01), flat shading takes
 *     the first vertex (flat_first), clockwise triangles are front faces;
 *   - colours are BGRA8, depth/stencil is D24S8 whatever the D3DFORMAT:
 *     surfaces keep a copy in their own format only while locked.
 */
#ifndef PORTALS_D3D9_PRIV_H
#define PORTALS_D3D9_PRIV_H

#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <d3d9.h>
#include "drv.h"
#include "ir_build.h"
#include "sm3_ir.h"
#include "glenums.h"
#include "winchain.h"

typedef struct d3d9_device d3d9_device;
typedef struct d3d9_surface d3d9_surface;
typedef struct d3d9_texture d3d9_texture;
typedef struct d3d9_swapchain d3d9_swapchain;

/* ---- formats (d3d9_fmt.c) ---- */
typedef struct d3d9_fmt_info { D3DFORMAT fmt; u8 bpp, depth, alpha, block; const char *name; } d3d9_fmt_info;     /* bpp: bytes per pixel (block formats: bytes per 4x4 block) */
const d3d9_fmt_info *d3d9_format(D3DFORMAT f);           /* NULL: not supported */
UINT d3d9_pitch(const d3d9_fmt_info *fi, UINT w);
UINT d3d9_rows(const d3d9_fmt_info *fi, UINT h);         /* rows of `pitch` bytes */
void d3d9_to_bgra(const d3d9_fmt_info *fi, const u8 *src, UINT pitch, u32 *dst, UINT w, UINT h);
void d3d9_from_bgra(const d3d9_fmt_info *fi, const u32 *src, u8 *dst, UINT pitch, UINT w, UINT h);
void d3d9_stretch(const u32 *src, int sw, int sh, const RECT *sr, u32 *dst, int dw, int dh, const RECT *dr, int linear);

/* ---- objects ---- */
struct d3d9_surface {
    IDirect3DSurface9 iface;
    LONG ref;                        /* own references (stand-alone surfaces); texture levels forward to the texture */
    d3d9_device *dev;
    IUnknown *container;             /* the texture / swap chain this belongs to, or NULL */
    drv_image *img; int img_borrowed;    /* borrowed: a swap chain's buffer (winchain.h), not destroyed with the surface */
    UINT w, h;
    D3DFORMAT fmt; const d3d9_fmt_info *fi;
    DWORD usage; D3DPOOL pool;
    D3DMULTISAMPLE_TYPE ms;
    u8 *lock_mem; UINT lock_pitch; int locked, lock_readonly; RECT lock_rect;
    d3d9_texture *tex; int level;    /* mip generation after writes to level 0 */
};

struct d3d9_texture {                /* IDirect3DTexture9 and IDirect3DCubeTexture9 */
    union { IDirect3DTexture9 tex; IDirect3DCubeTexture9 cube; IDirect3DBaseTexture9 base; } iface;
    LONG ref;
    d3d9_device *dev;
    int is_cube;
    drv_texture *drv;
    UINT w, h, levels;
    D3DFORMAT fmt; DWORD usage; D3DPOOL pool;
    DWORD lod; D3DTEXTUREFILTERTYPE autogen_filter;
    d3d9_surface *surf[6][PGL_MAX_LEVELS];
};

typedef struct d3d9_buffer {         /* vertex and index buffers */
    union { IDirect3DVertexBuffer9 vb; IDirect3DIndexBuffer9 ib; } iface;
    LONG ref;
    d3d9_device *dev;
    int is_index;
    u8 *data; UINT size;
    DWORD usage, fvf; D3DPOOL pool; D3DFORMAT fmt;
} d3d9_buffer;

typedef struct d3d9_vdecl {
    IDirect3DVertexDeclaration9 iface;
    LONG ref;
    d3d9_device *dev;
    D3DVERTEXELEMENT9 el[65]; UINT nel;      /* without the end marker */
    DWORD fvf;                               /* the FVF this was made from, 0 */
} d3d9_vdecl;

#define D3D9_PS_VARIANTS 4
typedef struct d3d9_shader {         /* IDirect3DVertexShader9 and IDirect3DPixelShader9 */
    union { IDirect3DVertexShader9 vs; IDirect3DPixelShader9 ps; } iface;
    LONG ref;
    d3d9_device *dev;
    int is_ps, id;
    DWORD *code; UINT ntokens;
    sm3_shader tr;                   /* vertex shaders, and the base translation of pixel shaders (no fog) */
    struct { int used, id; sm3_options opt; sm3_shader tr; } var[D3D9_PS_VARIANTS];      /* pixel shader variants with fog / cube stages */
} d3d9_shader;

struct d3d9_swapchain {
    IDirect3DSwapChain9Ex iface;
    LONG ref;
    d3d9_device *dev;
    D3DPRESENT_PARAMETERS pp;
    d3d9_surface *back;
    pgl_winchain chain;              /* the back buffer's images: shared with the compositor where possible */
    int mode_changed;                /* fullscreen: ChangeDisplaySettings was done */
    HWND hwnd;
    u64 last_present_us; u64 frames;
    int implicit;
    LONG saved_style; RECT saved_rect; int borderless;
};

typedef struct d3d9_query {
    IDirect3DQuery9 iface;
    LONG ref;
    d3d9_device *dev;
    D3DQUERYTYPE type;
    int issued;
} d3d9_query;

/* ---- device state: everything a state block can hold ---- */
#define D3D9_MAX_LIGHTS 32
#define D3D9_RS_COUNT 210
#define D3D9_SAMPLERS 20             /* 0-15 pixel, 16-19 vertex (D3DVERTEXTEXTURESAMPLER0..3) */
#define D3D9_TSS_COUNT 33
#define D3D9_SS_COUNT 14
#define D3D9_STREAMS 16
typedef struct d3d9_light { D3DLIGHT9 l; BOOL enabled, set; } d3d9_light;
typedef struct d3d9_state {
    DWORD rs[D3D9_RS_COUNT];
    DWORD tss[8][D3D9_TSS_COUNT];
    DWORD ss[D3D9_SAMPLERS][D3D9_SS_COUNT];
    D3DMATRIX world[4], view, proj, texmat[8];
    D3DVIEWPORT9 vp; RECT scissor;
    D3DMATERIAL9 material;
    d3d9_light light[D3D9_MAX_LIGHTS];
    float clip[6][4];
    d3d9_texture *tex[D3D9_SAMPLERS];
    struct { d3d9_buffer *vb; UINT offset, stride, freq; } stream[D3D9_STREAMS];
    d3d9_buffer *ib;
    d3d9_vdecl *decl; DWORD fvf;
    d3d9_shader *vs, *ps;
    float vs_c[256][4], ps_c[224][4];
    int   vs_i[16][4], ps_i[16][4];
    BOOL  vs_b[16], ps_b[16];
} d3d9_state;

/* which parts of d3d9_state a state block holds */
typedef struct d3d9_mask {
    u8 rs[D3D9_RS_COUNT], tss[8][D3D9_TSS_COUNT], ss[D3D9_SAMPLERS][D3D9_SS_COUNT];
    u8 world[4], view, proj, texmat[8], vp, scissor, material, light[D3D9_MAX_LIGHTS], clip[6];
    u8 tex[D3D9_SAMPLERS], stream[D3D9_STREAMS], freq[D3D9_STREAMS], ib, decl, vs, ps;
    u8 vs_c[256], ps_c[224], vs_i[16], ps_i[16], vs_b[16], ps_b[16];
} d3d9_mask;

typedef struct d3d9_stateblock {
    IDirect3DStateBlock9 iface;
    LONG ref;
    d3d9_device *dev;
    d3d9_state st; d3d9_mask mask;
} d3d9_stateblock;

/* ---- programs: a vertex half and a pixel half, each a shader or generated fixed-function GLSL ---- */
typedef struct d3d9_ffv_key {        /* what shapes the fixed-function vertex shader */
    u8 positiont, has_normal, has_diffuse, has_specular, has_psize, lighting, normalize, specular, local_viewer, colorvertex;
    u8 diffuse_src, ambient_src, specular_src, emissive_src;
    u8 fog, range_fog;               /* fog: 0 none, 1 linear, 2 exp, 3 exp2 (vertex fog), 4 from specular alpha, 5 the pixel stage needs z */
    u8 nlights, light_type[8];
    u8 tc_size[8];                   /* components of input texture coordinate set n, 0 = absent */
    u8 tci[8], tcgen[8], ttf[8];     /* per stage: input set, generation mode (D3DTSS_TCI_* >> 16), transform count (0 off, 2-4), */
    u8 ttf_proj[8];
    u8 clip_mask, point_scale;
} d3d9_ffv_key;
typedef struct d3d9_ffp_key {        /* ... and the fixed-function pixel shader */
    struct { u8 cop, carg0, carg1, carg2, aop, aarg0, aarg1, aarg2, tex /* 0 none, 1 2D, 2 cube */, proj, result_temp; } st[8];
    u8 specular, fog;                /* fog: 0 none, 1 vertex factor, 2 linear, 3 exp, 4 exp2 (table, from depth) */
} d3d9_ffp_key;

typedef struct d3d9_prog {
    int used; u32 stamp;
    int vs_id, ps_id;                /* shader ids, 0 = fixed function (then the key applies) */
    d3d9_ffv_key vkey; d3d9_ffp_key pkey;
    glsl_program *gp, *ff;           /* gp: what the driver got; ff: the GLSL program a fixed-function half came from (uniform names), may be gp itself */
    drv_program *dp;
    int ff_base;                     /* slot offset of the fixed-function uniforms */
    const sm3_shader *vtr, *ptr;     /* translations of the shader halves */
    int nslots;
    /* fixed-function uniform slots (already offset), -1 = not present */
    int u_wv, u_proj, u_nrm, u_ambient, u_md, u_ma, u_ms, u_me, u_power, u_lpos, u_ldir, u_ldif, u_lspec, u_lamb, u_latt, u_lspot,
        u_texmat, u_fog, u_fogcolor, u_tfactor, u_vp, u_clip, u_psize, u_tex[8], u_stconst[8];
} d3d9_prog;
#define D3D9_PROG_CACHE 128

struct d3d9_device {
    IDirect3DDevice9Ex iface;
    LONG ref;
    IDirect3D9Ex *d3d; int is_ex;
    pgl_driver *drv;
    D3DDEVICE_CREATION_PARAMETERS cp;
    d3d9_swapchain *swap[8]; int nswap;
    d3d9_surface *rt[4], *ds, *auto_ds;
    d3d9_state st;
    d3d9_stateblock *recording;
    int in_scene, shader_ids;
    d3d9_prog progs[D3D9_PROG_CACHE]; u32 prog_stamp;
    glsl_shader *stub_vs, *stub_fs;
    /* scratch for draws */
    float (*attr_buf)[4]; size_t attr_cap;
    u32 *idx_buf; size_t idx_cap;
    float (*uniforms)[4]; int uniform_cap;
    CRITICAL_SECTION lock;
    u64 draws, frames;
};

/* the uniform layout of translated shaders; fixed-function uniforms follow at D3D9_FF_BASE */
extern const sm3_layout d3d9_layout;
#define D3D9_FF_BASE 576

static inline d3d9_device *dev_from(IDirect3DDevice9Ex *i) { return (d3d9_device *)i; }
static inline d3d9_surface *surf_from(IDirect3DSurface9 *i) { return (d3d9_surface *)i; }
static inline d3d9_texture *tex_from(IDirect3DBaseTexture9 *i) { return (d3d9_texture *)i; }

/* d3d9_res.c */
HRESULT d3d9_surface_create(d3d9_device *dev, UINT w, UINT h, D3DFORMAT fmt, DWORD usage, D3DPOOL pool, IUnknown *container, d3d9_surface **out);
void    d3d9_surface_destroy(d3d9_surface *s);          /* a surface owned by a container */
void    d3d9_surface_fill(d3d9_surface *s, const RECT *r, u32 bgra);
void    d3d9_surface_touched(d3d9_surface *s);          /* its image was rendered to or copied into */
HRESULT d3d9_surface_copy(d3d9_surface *src, const RECT *sr, d3d9_surface *dst, const RECT *dr, int linear);
HRESULT d3d9_texture_create(d3d9_device *dev, int cube, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, d3d9_texture **out);
void    d3d9_texture_genmips(d3d9_texture *t);
HRESULT d3d9_buffer_create(d3d9_device *dev, int index, UINT size, DWORD usage, DWORD fvf, D3DFORMAT fmt, D3DPOOL pool, d3d9_buffer **out);
HRESULT d3d9_vdecl_create(d3d9_device *dev, const D3DVERTEXELEMENT9 *el, DWORD fvf, d3d9_vdecl **out);
HRESULT d3d9_shader_create(d3d9_device *dev, int ps, const DWORD *code, d3d9_shader **out);
const sm3_shader *d3d9_shader_variant(d3d9_shader *s, const sm3_options *opt, int *id);
HRESULT d3d9_query_create(d3d9_device *dev, D3DQUERYTYPE type, d3d9_query **out);
HRESULT d3d9_swapchain_create(d3d9_device *dev, D3DPRESENT_PARAMETERS *pp, int implicit, d3d9_swapchain **out);
HRESULT d3d9_swapchain_present(d3d9_swapchain *sc, const RECT *src, const RECT *dst, HWND override);
HRESULT d3d9_swapchain_reset(d3d9_swapchain *sc, D3DPRESENT_PARAMETERS *pp);
void    d3d9_swapchain_destroy(d3d9_swapchain *sc);
/* d3d9_ff.c */
void    d3d9_ff_keys(d3d9_device *dev, const d3d9_vdecl *decl, d3d9_ffv_key *vk, d3d9_ffp_key *pk);
char   *d3d9_ff_vertex_source(const d3d9_ffv_key *k);    /* malloc'ed GLSL */
char   *d3d9_ff_pixel_source(const d3d9_ffp_key *k);
void    d3d9_ff_uniforms(d3d9_device *dev, const d3d9_prog *p, float (*U)[4]);
extern const glsl_binding d3d9_ff_attribs[];
enum { FFA_POS, FFA_NORMAL, FFA_DIFFUSE, FFA_SPECULAR, FFA_TEX0, FFA_PSIZE = FFA_TEX0 + 8, FFA_COUNT };
extern const char *const d3d9_ff_vary_names[SM3_V_COUNT];
/* d3d9_draw.c */
HRESULT d3d9_draw(d3d9_device *dev, D3DPRIMITIVETYPE type, int base_vertex, UINT min_index, UINT num_verts, UINT start, UINT prim_count,
                  const void *up_verts, UINT up_stride, const void *up_idx, D3DFORMAT up_idx_fmt, int indexed);
HRESULT d3d9_clear(d3d9_device *dev, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
void    d3d9_progs_flush(d3d9_device *dev, int shader_id);       /* drop cached programs (all: shader_id 0) */
void    d3d9_fill_targets(d3d9_device *dev, pgl_draw_state *st);
/* d3d9_device.c */
HRESULT d3d9_device_create(IDirect3D9Ex *d3d, int is_ex, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp, d3d9_device **out);
void    d3d9_state_defaults(d3d9_device *dev);
void    d3d9_fvf_to_decl(DWORD fvf, D3DVERTEXELEMENT9 *el, UINT *n);
pgl_driver *d3d9_driver(void);
void    d3d9_trace(const char *fmt, ...);

#endif
