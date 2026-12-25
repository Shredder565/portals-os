/*
 * drv.h - the driver interface of Portals GL: everything a front end - the
 * GL one (gl_*.c), Direct3D 9 (../../d3d9) and Direct3D 11 (../../d3d11) -
 * asks of a rendering backend. The software rasteriser (sw_*.c) is the
 * first backend; a GPU backend (Intel Gen, virtio-gpu virgl, NVIDIA)
 * implements the same table. See ../README.md, "What a hardware backend
 * must implement".
 *
 * The model is that of a modern GPU API, so a hardware backend maps 1:1:
 *   - images: 2D pixel storage owned by the driver (a texture level or cube
 *     face, a renderbuffer, a window's back buffer); BGRA8 or D24S8;
 *   - textures: a set of images (faces x levels) to sample from;
 *   - programs: a linked pair of IR programs (ir.h) with its uniform layout;
 *   - a draw is one command: an immutable state block (pgl_draw_state:
 *     framebuffer, viewport, rasteriser, depth/stencil, blend, program,
 *     uniform values, texture bindings with sampler state) + vertex streams
 *     (unshaded attributes: the backend runs the vertex shader) + indices.
 *     Backends may queue commands (the software one bins them into tiles)
 *     and execute them at flush(); reads and writes of an image the queue
 *     uses flush first.
 * Fixed-function GL and Direct3D 9 never reach the driver: the front ends
 * turn them into GLSL (gl_ff.c, d3d9_ff.c), and Direct3D byte code is
 * translated (sm3_ir.c, dxbc_ir.c), so a backend only ever sees shader IR.
 * Direct3D's conventions are bits of the state block (clip_z01,
 * flat_first, a negative vp_h), not a second code path.
 */
#ifndef PGL_DRV_H
#define PGL_DRV_H

#include "glsl.h"

typedef struct pgl_driver pgl_driver;
typedef struct drv_image drv_image;
typedef struct drv_texture drv_texture;
typedef struct drv_program drv_program;

enum { PGL_FMT_BGRA8, PGL_FMT_D24S8 };       /* u32 per pixel: 0xAARRGGBB / depth << 8 | stencil */
#define PGL_MAX_TEX_UNITS 32
#define PGL_MAX_LEVELS 15                    /* 16384 */
#define PGL_MAX_TEX_SIZE 8192

typedef struct pgl_sampler {
    u16 min_filter, mag_filter;              /* GL_NEAREST ... GL_LINEAR_MIPMAP_LINEAR */
    u16 wrap_s, wrap_t, wrap_r;
    u16 compare_mode, compare_func;          /* GL_COMPARE_REF_TO_TEXTURE / GL_NONE */
    float lod_bias, min_lod, max_lod;
    int base_level, max_level;
    float border[4];
} pgl_sampler;

typedef struct pgl_stencil_side { u16 func, sfail, zfail, zpass; u8 ref, mask, wmask; } pgl_stencil_side;

typedef struct pgl_draw_state {
    /* framebuffer */
    drv_image *color[PGL_MAX_DRAWBUFS];      /* NULL = none */
    drv_image *depth;                        /* D24S8 or NULL */
    int   fb_width, fb_height;
    /* viewport transform and scissor (window coordinates, y up) */
    float vp_x, vp_y, vp_w, vp_h, depth_near, depth_far;
    int   scissor_on, scissor[4];            /* x, y, w, h */
    /* rasteriser */
    u8    cull;                              /* bit 0: cull front, bit 1: cull back */
    u8    front_ccw, flatshade, two_side;
    u16   poly_front, poly_back;             /* GL_FILL / GL_LINE / GL_POINT */
    u8    offset_fill, offset_line, offset_point, point_sprite, program_point_size, depth_clamp;
    u8    clip_planes;                       /* mask of enabled gl_ClipDistance[] */
    u8    clip_z01;                          /* clip space z in [0, w] (Direct3D) instead of [-w, w] (OpenGL): the near plane is z = 0,
                                                window z = z/w * (far - near) + near */
    u8    flat_first;                        /* flat shading takes the first vertex of a primitive (Direct3D), not the last (OpenGL) */
    float offset_factor, offset_units, point_size, line_width;
    /* per-fragment */
    u8    alpha_test; u16 alpha_func; float alpha_ref;
    u8    depth_test, depth_write; u16 depth_func;
    u8    stencil_test; pgl_stencil_side stencil[2];     /* front, back */
    u8    blend; u16 blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, blend_eq_rgb, blend_eq_a;
    float blend_color[4];
    u8    logic_op_on; u16 logic_op;
    u8    color_mask;                        /* bit 0 R, 1 G, 2 B, 3 A */
    /* program, uniforms, textures */
    drv_program *program;
    const float (*uniforms)[4]; int nslots;  /* copied by the driver if it queues */
    drv_texture *tex[PGL_MAX_TEX_UNITS];
    pgl_sampler  samp[PGL_MAX_TEX_UNITS];
} pgl_draw_state;

typedef struct pgl_draw {
    u32 mode;                                /* GL_POINTS ... GL_POLYGON */
    int count;                               /* vertices to assemble */
    const u32 *indices;                      /* NULL: 0, 1, 2 ...; else indexes into the streams */
    int nverts;                              /* vertices in the streams */
    const float (*attr[PGL_ATTR_COUNT])[4];  /* per-vertex stream, or NULL: attr_const */
    float attr_const[PGL_ATTR_COUNT][4];
    int vertex_id_base, instance_id;
} pgl_draw;

#define PGL_CLEAR_COLOR 1
#define PGL_CLEAR_DEPTH 2
#define PGL_CLEAR_STENCIL 4

struct pgl_driver {
    const char *name;                        /* glGetString(GL_RENDERER) */
    void (*destroy)(pgl_driver *d);
    /* images */
    drv_image *(*image_create)(pgl_driver *d, int w, int h, int fmt);
    void (*image_destroy)(pgl_driver *d, drv_image *img);
    void (*image_write)(pgl_driver *d, drv_image *img, int x, int y, int w, int h, const u32 *px, int stride);   /* stride in pixels */
    void (*image_read)(pgl_driver *d, drv_image *img, int x, int y, int w, int h, u32 *px, int stride);
    u32 *(*image_map)(pgl_driver *d, drv_image *img);    /* optional (NULL on GPUs): the pixels, row 0 first, after a flush; the caller may write them */
    /* optional: an image whose pixels are the caller's memory (w * h u32, row 0 first) - a window surface the
     * compositor reads (win32/gui "shared surfaces"); a GPU backend imports the scan-out buffer here or leaves it NULL */
    drv_image *(*image_wrap)(pgl_driver *d, int w, int h, int fmt, u32 *pixels);
    /* textures */
    drv_texture *(*texture_create)(pgl_driver *d, int target);     /* PGL_TEX_* */
    void (*texture_destroy)(pgl_driver *d, drv_texture *t);
    void (*texture_set_image)(pgl_driver *d, drv_texture *t, int face, int level, drv_image *img);
    /* programs: the IR stays owned by the caller and must outlive the handle */
    drv_program *(*program_create)(pgl_driver *d, const glsl_program *ir);
    void (*program_destroy)(pgl_driver *d, drv_program *p);
    /* commands */
    void (*draw)(pgl_driver *d, const pgl_draw_state *st, const pgl_draw *dr);
    void (*clear)(pgl_driver *d, const pgl_draw_state *st, int what, const float color[4], float depth, int stencil, int stencil_mask);
    void (*flush)(pgl_driver *d);            /* execute everything queued; returns when done */
    /* statistics for tests */
    u64 tris_in, tris_drawn, fragments;
    u64 hiz_blocks, hiz_tiles;               /* 4x4 blocks / (triangle, tile) pairs the hierarchical depth test rejected */
};

pgl_driver *sw_driver_create(void);          /* the software rasteriser */
pgl_driver *pgl_driver_create(void);         /* what front ends call: the graphics card if it is usable and switched on (gen9_sys.c), else software */

#endif
