/*
 * glsl.h - the GLSL compiler of Portals GL: preprocessor, parser and type
 * checker (GLSL 1.10 - 3.30, the subset programs use), and the linker that
 * turns a vertex + fragment shader into two IR programs (ir.h) with one
 * uniform storage, an attribute map and a varying map.
 */
#ifndef PGL_GLSL_H
#define PGL_GLSL_H

#include "ir.h"

enum { GLSL_VERTEX, GLSL_FRAGMENT };

typedef struct glsl_shader glsl_shader;

/* Compile one shader. Returns NULL on error; *log gets "ERROR: 0:LINE: ..."
 * lines (malloc'ed, also on success: warnings or ""). */
glsl_shader *glsl_compile(int stage, const char *src, char **log);
void glsl_shader_free(glsl_shader *s);
int  glsl_shader_version(const glsl_shader *s);

/* ---- linking ---- */
#define PGL_MAX_ATTRIBS 16
#define PGL_MAX_VARYING 32          /* vec4 slots */
#define PGL_MAX_DRAWBUFS 8
/* attribute sources: 0..15 generic (0 = gl_Vertex too), then the
 * conventional arrays of the compatibility profile */
enum { PGL_ATTR_NORMAL = 16, PGL_ATTR_COLOR, PGL_ATTR_COLOR2, PGL_ATTR_FOG, PGL_ATTR_TEX0,
       PGL_ATTR_VERTEXID = PGL_ATTR_TEX0 + 8, PGL_ATTR_INSTANCEID, PGL_ATTR_COUNT };
/* fragment inputs that are not varyings */
enum { PGL_FIN_FRAGCOORD = 100, PGL_FIN_FACING, PGL_FIN_POINTCOORD, PGL_FIN_ZERO };
#define PGL_VARY_FLAT 1
#define PGL_VARY_NOPERSP 2
#define PGL_VARY_COLOR 4           /* gl_Color / gl_SecondaryColor: flat under glShadeModel(GL_FLAT) */

typedef struct pgl_uniform {
    char  name[96];         /* "u", "a[0]" for arrays, "s.m", "l[1].c" */
    u32   gltype;           /* GL_FLOAT_VEC4, GL_FLOAT_MAT4, GL_SAMPLER_2D, GL_INT... */
    int   size;             /* array length (1 = no array) */
    int   slot;             /* first vec4 slot in the storage */
    int   stride;           /* slots per array element */
    int   cols, rows;       /* matrix columns / vector size */
    int   base;             /* 0 float, 1 int, 2 bool, 3 sampler, 4 uint */
    int   state;            /* > 0: built-in state uniform (gl_*), filled by the GL */
    int   active;           /* listed by glGetActiveUniform */
    int   sampler_target;   /* PGL_TEX_* | PGL_TEX_SHADOW */
} pgl_uniform;

typedef struct pgl_attrib {
    char name[64];
    u32  gltype;
    int  location, slots;   /* slots: mat4 = 4 */
    int  builtin;           /* gl_Vertex... */
} pgl_attrib;

typedef struct glsl_program {
    ir_prog vs, fs;
    pgl_uniform *uniforms; int nuniforms;
    int nslots;                       /* uniform storage size (vec4) */
    float (*init)[4];                 /* initial uniform values */
    pgl_attrib *attribs; int nattribs;
    /* vertex stage inputs: register <- attribute source PGL_ATTR_* / generic location */
    struct { u16 reg; u8 src, slot; } vs_in[48]; int nvs_in;
    /* vertex stage outputs */
    int pos_reg, psize_reg;           /* -1 if not written */
    int clipdist_reg, nclipdist;      /* gl_ClipDistance[] */
    int clipvertex_reg;               /* gl_ClipVertex, -1 */
    int nvary;                        /* varying vec4 slots */
    struct { s16 reg; s16 back; u8 flags, ncomp; } vary[PGL_MAX_VARYING];   /* back: VS register of the back colour, -1 */
    char vary_name[PGL_MAX_VARYING][24];                                     /* the fragment shader's name of each slot ("" for the 2nd.. slot of a matrix/array) */
    /* fragment stage inputs: register <- varying slot or PGL_FIN_* */
    struct { u16 reg; s16 src; } fs_in[PGL_MAX_VARYING + 4]; int nfs_in;
    int color_reg[PGL_MAX_DRAWBUFS];  /* -1 = not written */
    int frag_broadcast;               /* gl_FragColor: color_reg[0] goes to every draw buffer */
    int depth_reg;
    char *frag_out_names[PGL_MAX_DRAWBUFS];
    u32 state_mask[4];                /* which PGL_STATE_* the program reads (bit set) */
} glsl_program;

/* binding tables given by the API (glBindAttribLocation, glBindFragDataLocation): NULL-terminated */
typedef struct { const char *name; int loc; } glsl_binding;

glsl_program *glsl_link(glsl_shader *vs, glsl_shader *fs, const glsl_binding *attr_bind,
                        const glsl_binding *frag_bind, char **log);
void glsl_program_free(glsl_program *p);
int  glsl_find_uniform(const glsl_program *p, const char *name, int *elem);   /* index, -1 */

/* Built-in state uniforms (pgl_uniform.state): the GL fills them per draw */
enum {
    PGL_STATE_NONE,
    PGL_STATE_MV, PGL_STATE_P, PGL_STATE_MVP, PGL_STATE_TEXMAT,       /* TEXMAT: array of 8 */
    PGL_STATE_MV_INV, PGL_STATE_P_INV, PGL_STATE_MVP_INV,
    PGL_STATE_MV_T, PGL_STATE_P_T, PGL_STATE_MVP_T,
    PGL_STATE_MV_INVT, PGL_STATE_P_INVT, PGL_STATE_MVP_INVT,
    PGL_STATE_NORMALMAT, PGL_STATE_NORMALSCALE,
    PGL_STATE_LIGHT,                 /* gl_LightSource[8] */
    PGL_STATE_MATERIAL_F, PGL_STATE_MATERIAL_B,
    PGL_STATE_LIGHTMODEL,
    PGL_STATE_LMPROD_F, PGL_STATE_LMPROD_B,
    PGL_STATE_LPROD_F, PGL_STATE_LPROD_B,
    PGL_STATE_DEPTHRANGE, PGL_STATE_CLIPPLANE, PGL_STATE_POINT, PGL_STATE_TEXENVCOLOR,
    PGL_STATE_EYEPLANE_S, PGL_STATE_EYEPLANE_T, PGL_STATE_EYEPLANE_R, PGL_STATE_EYEPLANE_Q,
    PGL_STATE_OBJPLANE_S, PGL_STATE_OBJPLANE_T, PGL_STATE_OBJPLANE_R, PGL_STATE_OBJPLANE_Q,
    PGL_STATE_FOG,
    PGL_STATE_PRIV_ALPHAREF,         /* private uniforms of the fixed-function shaders */
    PGL_STATE_COUNT
};

#endif
