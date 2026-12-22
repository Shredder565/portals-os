/*
 * gl_ctx.h - the GL front end's context: all OpenGL state, the object
 * tables, and the internal functions shared by gl_*.c. The front end owns
 * the API semantics (state, objects, errors, client arrays, pixel formats,
 * display lists, fixed function -> GLSL) and talks to a backend only
 * through drv.h.
 */
#ifndef PGL_GL_CTX_H
#define PGL_GL_CTX_H

#include "drv.h"
#include "glenums.h"

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean, GLubyte;
typedef signed char GLbyte;
typedef short GLshort;
typedef unsigned short GLushort;
typedef float GLfloat, GLclampf;
typedef double GLdouble, GLclampd;
typedef void GLvoid;
typedef char GLchar;
typedef ptrdiff_t GLintptr, GLsizeiptr;
#define GL_TRUE 1
#define GL_FALSE 0

/* every exported function is marked PGLAPI: tools/mkexports.py collects the names */
#define PGLAPI

#define MAX_TEX_UNITS 8          /* fixed-function units / texture coordinate sets */
#define MAX_IMAGE_UNITS 32       /* texture image units for shaders */
#define MAX_LIGHTS 8
#define MAX_CLIP 8
#define MATRIX_DEPTH 32

/* ---- name tables ---- */
typedef struct { void **p; int n; } nametab;
void *nt_get(const nametab *t, GLuint name);
void  nt_set(nametab *t, GLuint name, void *obj);
GLuint nt_alloc(nametab *t, int count);          /* count consecutive free names (reserved with a marker) */
#define NT_RESERVED ((void *)1)
static inline int nt_live(void *p) { return p && p != NT_RESERVED; }

/* ---- objects ---- */
typedef struct gl_buffer { GLuint name; u8 *data; size_t size; GLenum usage; int mapped; int refs; } gl_buffer;

typedef struct gl_image { int w, h; GLenum internal; drv_image *img; } gl_image;
typedef struct gl_texture {
    GLuint name; GLenum target; int tgt;          /* PGL_TEX_* */
    pgl_sampler samp;
    int gen_mipmap;
    GLenum base_format;                           /* GL_RGBA, GL_RGB, GL_ALPHA, GL_LUMINANCE..., of level 0 */
    gl_image img[6][PGL_MAX_LEVELS];
    drv_texture *drv;
    int refs;
} gl_texture;

typedef struct gl_renderbuffer { GLuint name; int w, h; GLenum internal; drv_image *img; int refs; } gl_renderbuffer;
typedef struct gl_attach { GLenum type; GLuint name; gl_texture *tex; gl_renderbuffer *rb; int level, face; } gl_attach;
typedef struct gl_framebuffer { GLuint name; gl_attach color[PGL_MAX_DRAWBUFS], depth, stencil; GLenum drawbuf[PGL_MAX_DRAWBUFS]; int ndrawbuf; GLenum readbuf; } gl_framebuffer;

typedef struct gl_shader { GLuint name; int kind; GLenum type; char *src; glsl_shader *sh; char *log; int compiled, deleted, refs; } gl_shader;
typedef struct gl_program {
    GLuint name; int kind;                        /* kind: 1 shader, 2 program (one name space) */
    gl_shader *sh[8]; int nsh;
    glsl_program *gp; drv_program *drv;
    float (*uvals)[4];
    char *log; int linked, deleted, validated;
    glsl_binding attr_bind[32]; int nattr_bind;
    glsl_binding frag_bind[8]; int nfrag_bind;
    gl_shader *ff_vs, *ff_fs;                     /* generated stage when the program has only one */
} gl_program;

typedef struct gl_array { u8 enabled, size, normalized, integer; GLenum type; int stride; const void *ptr; gl_buffer *buf; GLuint divisor; } gl_array;
typedef struct gl_vao { GLuint name; gl_array a[PGL_ATTR_COUNT]; gl_buffer *elem; } gl_vao;

/* display lists */
typedef union { float f; int i; GLuint u; void *p; } dlarg;
typedef struct gl_list { dlarg *ops; int n, cap; } gl_list;

/* objects shared between contexts (wglShareLists) */
typedef struct gl_shared { int refs; nametab textures, buffers, shaders /* and programs */, lists, renderbuffers; plat_mutex lock; } gl_shared;

/* ---- state groups ---- */
typedef struct { float ambient[4], diffuse[4], specular[4], position[4], spot_dir[3], spot_exp, spot_cutoff, att[3]; u8 enabled; } gl_light;
typedef struct { float ambient[4], diffuse[4], specular[4], emission[4], shininess; } gl_material;
typedef struct {
    u8 enabled[5];                                /* indexed by PGL_TEX_1D..PGL_TEX_RECT */
    GLenum env_mode; float env_color[4];
    GLenum combine_rgb, combine_a, src_rgb[3], src_a[3], op_rgb[3], op_a[3]; float scale_rgb, scale_a;
    u8 gen[4]; GLenum gen_mode[4]; float obj_plane[4][4], eye_plane[4][4];
    float lod_bias;
} gl_texunit;

typedef struct gl_attribs {
    /* current */
    float cur[PGL_ATTR_COUNT][4];
    float raster_pos[4]; u8 raster_valid;
    /* enables and per-fragment state */
    u8 alpha_test, blend, color_material, cull_face, depth_test, dither, fog, lighting, line_smooth, line_stipple, logic_op,
       normalize, rescale_normal, point_smooth, polygon_smooth, scissor_test, stencil_test, offset_fill, offset_line, offset_point,
       multisample, point_sprite, program_point_size, vp_two_side, depth_clamp, color_sum, stencil_two_side_dummy;
    u8 clip_enabled[MAX_CLIP];
    GLenum alpha_func; float alpha_ref;
    GLenum blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, blend_eq_rgb, blend_eq_a; float blend_color[4];
    GLenum logic_op_mode;
    u8 color_mask[4];
    float clear_color[4], clear_depth; int clear_stencil;
    GLenum depth_func; u8 depth_mask; float depth_near, depth_far;
    pgl_stencil_side stencil[2];
    /* rasterisation */
    GLenum cull_mode, front_face, poly_mode[2], shade_model;
    float offset_factor, offset_units, point_size, line_width;
    /* viewport, scissor */
    int viewport[4], scissor[4];
    /* lighting */
    gl_light light[MAX_LIGHTS]; gl_material mat[2];
    float lm_ambient[4]; u8 lm_local_viewer, lm_two_side; GLenum lm_color_control;
    GLenum cm_face, cm_mode;
    /* fog */
    GLenum fog_mode, fog_coord_src; float fog_color[4], fog_density, fog_start, fog_end;
    /* transform */
    GLenum matrix_mode;
    float clip_plane[MAX_CLIP][4];                /* eye space */
    /* texture */
    int active_unit;
    gl_texunit unit[MAX_TEX_UNITS];
    GLuint bound_tex[MAX_IMAGE_UNITS][PGL_TEX_TARGETS];
    /* hints, pixel transfer, misc */
    GLenum hint_persp, hint_fog, hint_line, hint_point, hint_poly, hint_mipmap;
    float pixel_zoom[2];
    GLenum draw_buffer, read_buffer;
    int list_base;
} gl_attribs;

typedef struct { float m[16]; } mat4;
typedef struct { mat4 *stack; int depth, max; } mstack;

typedef struct gl_pixelstore { int alignment, row_length, skip_rows, skip_pixels, swap_bytes, image_height, skip_images; } gl_pixelstore;

/* cache of generated fixed-function programs */
typedef struct ff_key { u8 b[256]; } ff_key;
typedef struct ff_entry { ff_key key; gl_program *prog; u64 used; } ff_entry;

typedef struct gl_context {
    pgl_driver *drv;
    gl_shared *sh;
    int core_profile, version_major, version_minor;
    GLenum error;
    /* the window (default framebuffer): set by WGL / the host harness */
    drv_image *win_color, *win_depth; int win_w, win_h; int win_double;
    void (*present_front)(struct gl_context *c);  /* single-buffered: glFlush shows the image */
    void (*on_viewport)(struct gl_context *c);    /* glViewport: the window may have been resized */
    void *winsys;
    int first_viewport_done;
    /* state */
    gl_attribs a;
    gl_attribs *attr_stack[16]; GLbitfield attr_mask[16]; int attr_depth;
    mstack modelview, projection, texmat[MAX_TEX_UNITS], *cur_stack;
    u32 matrix_gen;
    gl_pixelstore pack, unpack;
    int client_unit;
    /* objects */
    nametab vaos, fbos;
    gl_vao *vao, default_vao;
    gl_buffer *array_buf, *pixel_pack_buf, *pixel_unpack_buf, *uniform_buf, *copy_read_buf, *copy_write_buf;
    gl_framebuffer *draw_fbo, *read_fbo;
    gl_renderbuffer *rb;
    gl_program *program;
    gl_texture *default_tex[PGL_TEX_TARGETS];
    /* immediate mode */
    int in_begin; GLenum imm_mode;
    float (*imm[PGL_ATTR_COUNT])[4]; int imm_n, imm_cap; u32 imm_active;
    /* display lists */
    gl_list *dl_cur; GLuint dl_name; GLenum dl_mode; int dl_depth;
    /* selection / feedback (stubs) */
    GLenum render_mode; GLuint *select_buf; int select_size; int name_depth;
    /* scratch for draws */
    float (*stream[PGL_ATTR_COUNT])[4]; int stream_cap[PGL_ATTR_COUNT];
    u32 *idx_tmp; int idx_cap;
    /* fixed function */
    ff_entry ff[64]; int nff; u64 ff_clock;
    char *ext_string;
    int swap_interval;
    u64 frame;
} gl_context;

/* the calling thread's current context: a TLS slot on Windows (wgl.c), a __thread variable on the host */
#ifdef _WIN32
gl_context *pgl_get_current(void) __attribute__((pure));
void pgl_set_current(gl_context *c);
#define pgl_cur (pgl_get_current())
#else
extern __thread gl_context *pgl_cur_tls;
#define pgl_cur pgl_cur_tls
static inline void pgl_set_current(gl_context *c) { pgl_cur_tls = c; }
#endif
#define C pgl_cur
#define CTX_OR_RETURN(...) do { if (!pgl_cur) return __VA_ARGS__; } while (0)

/* gl_state.c */
gl_context *pgl_context_create(pgl_driver *drv, gl_context *share, int core, int major, int minor);
void pgl_context_destroy(gl_context *c);
void pgl_make_current(gl_context *c);
void pgl_set_window(gl_context *c, drv_image *color, drv_image *depth, int w, int h, int dbl);
void pgl_error(GLenum e);
void pgl_flush_draws(void);                     /* drv->flush */
void pgl_share(gl_context *a, gl_context *b);
/* gl_matrix.c */
void mat_identity(float *m);
void mat_mul(float *out, const float *a, const float *b);      /* out = a * b (column-major) */
int  mat_invert(float *out, const float *m);
void mat_transpose(float *out, const float *m);
void mstack_init(mstack *s, int max);
#define MTOP(s) ((s)->stack[(s)->depth].m)
/* gl_vtx.c */
void pgl_color_material_update(gl_context *c);
void pgl_imm_flush_for_state(void);             /* inside glBegin: emit what is complete before a material change */
int  pgl_build_state(gl_context *c, pgl_draw_state *ds, gl_program *prog);
void pgl_fb_images(gl_context *c, gl_framebuffer *fb, pgl_draw_state *ds);
gl_buffer *pgl_buffer_for_target(GLenum target, int *ok);
/* gl_tex.c */
gl_texture *pgl_tex_bound(int unit, int tgt);
gl_texture *pgl_tex_lookup(GLuint name);
void pgl_tex_free(gl_context *c, gl_texture *t);
int  pgl_tex_target(GLenum target, int *face);
drv_image *pgl_tex_complete(gl_texture *t);     /* level-0 image if the texture can be sampled */
void pgl_tex_storage(gl_texture *t, int face, int level, int w, int h, GLenum internal);
int  pgl_unpack_pixels(const gl_pixelstore *ps, int w, int h, GLenum format, GLenum type, const void *src, GLenum base, int depth_fmt, u32 *dst);
int  pgl_pack_pixels(const gl_pixelstore *ps, int w, int h, GLenum format, GLenum type, const u32 *src, int src_is_depth, void *dst);
GLenum pgl_base_format(GLenum internal);
/* gl_fbo.c */
drv_image *pgl_attach_image(const gl_attach *a);
void pgl_fbo_detach_tex(gl_context *c, gl_texture *t);
/* gl_prog.c */
gl_program *pgl_program_lookup(GLuint name);
void pgl_program_free(gl_context *c, gl_program *p);
int  pgl_program_link(gl_context *c, gl_program *p);
void pgl_fill_state_uniforms(gl_context *c, gl_program *p);
/* gl_ff.c */
gl_program *pgl_ff_program(gl_context *c);
const char *pgl_ff_default_vs(void);
const char *pgl_ff_default_fs(void);
void pgl_ff_free(gl_context *c);
/* gl_list.c */
int  dl_rec(int op, int n, const dlarg *args);  /* 1: compiled only (do not execute now) */
#define DL(op, n, ...) do { if (pgl_cur->dl_cur) { dlarg a_[] = { __VA_ARGS__ }; if (dl_rec(op, n, a_)) return; } } while (0)
#define DF(x) { .f = (float)(x) }
#define DI(x) { .i = (int)(x) }
enum { DL_BEGIN = 1, DL_END, DL_VERTEX, DL_ATTR, DL_MATERIAL, DL_LIGHT, DL_LIGHTMODEL, DL_COLORMATERIAL, DL_SHADEMODEL, DL_ENABLE, DL_DISABLE,
       DL_MATRIXMODE, DL_LOADIDENTITY, DL_LOADMATRIX, DL_MULTMATRIX, DL_PUSHMATRIX, DL_POPMATRIX, DL_BINDTEXTURE, DL_TEXENV, DL_TEXGEN,
       DL_TEXPARAM, DL_BLENDFUNC, DL_BLENDEQ, DL_DEPTHFUNC, DL_DEPTHMASK, DL_ALPHAFUNC, DL_CULLFACE, DL_FRONTFACE, DL_POLYGONMODE,
       DL_POLYGONOFFSET, DL_LINEWIDTH, DL_POINTSIZE, DL_CLEAR, DL_CLEARCOLOR, DL_CLEARDEPTH, DL_VIEWPORT, DL_SCISSOR, DL_COLORMASK,
       DL_STENCILFUNC, DL_STENCILOP, DL_STENCILMASK, DL_FOG, DL_CALLLIST, DL_PUSHATTRIB, DL_POPATTRIB, DL_ACTIVETEXTURE, DL_CLIPPLANE,
       DL_USEPROGRAM, DL_DEPTHRANGE, DL_CLEARSTENCIL, DL_LOGICOP, DL_BLENDCOLOR };

#include "gl_protos.h"

#endif

