/*
 * gl_ff.c - the fixed-function pipeline as generated GLSL.
 *
 * Lighting, materials, fog, texture environments, texture coordinate
 * generation and user clip planes are state here; when a draw has no
 * program, pgl_ff_program() builds (and caches, keyed by the state that
 * shapes the code) a GLSL 1.20 vertex + fragment shader that does what the
 * OpenGL 1.x/2.x specification says, using the compatibility built-ins
 * (gl_LightSource[], gl_FrontMaterial, gl_TextureMatrix[] ...). So drivers
 * only ever see shader IR.
 */
#include "gl_ctx.h"
#include <stdarg.h>

#define NOBEGIN() do { if (C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; } } while (0)

/* ==== lighting state ===================================================== */
static void xform_dir(const float *m, const float *v, float *o) { for (int i = 0; i < 3; i++) o[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2]; }

static void lightfv(GLenum light, GLenum pname, const float *v)
{
    if (light - GL_LIGHT0 >= MAX_LIGHTS) { pgl_error(GL_INVALID_ENUM); return; }
    gl_light *l = &C->a.light[light - GL_LIGHT0];
    const float *mv = MTOP(&C->modelview);
    switch (pname) {
    case GL_AMBIENT: memcpy(l->ambient, v, 16); break;
    case GL_DIFFUSE: memcpy(l->diffuse, v, 16); break;
    case GL_SPECULAR: memcpy(l->specular, v, 16); break;
    case GL_POSITION: for (int i = 0; i < 4; i++) l->position[i] = mv[i] * v[0] + mv[4 + i] * v[1] + mv[8 + i] * v[2] + mv[12 + i] * v[3]; break;
    case GL_SPOT_DIRECTION: xform_dir(mv, v, l->spot_dir); break;
    case GL_SPOT_EXPONENT: l->spot_exp = v[0]; break;
    case GL_SPOT_CUTOFF: l->spot_cutoff = v[0]; break;
    case GL_CONSTANT_ATTENUATION: l->att[0] = v[0]; break;
    case GL_LINEAR_ATTENUATION: l->att[1] = v[0]; break;
    case GL_QUADRATIC_ATTENUATION: l->att[2] = v[0]; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glLightfv(GLenum light, GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    int n = (pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR || pname == GL_POSITION) ? 4 : pname == GL_SPOT_DIRECTION ? 3 : 1;
    float f[4] = { 0, 0, 0, 0 };
    memcpy(f, v, (size_t)n * 4);
    DL(DL_LIGHT, 6, DI(light), DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    NOBEGIN(); lightfv(light, pname, f);
}
PGLAPI void glLightf(GLenum light, GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glLightfv(light, pname, f); }
PGLAPI void glLighti(GLenum light, GLenum pname, GLint v) { glLightf(light, pname, (float)v); }
PGLAPI void glLightiv(GLenum light, GLenum pname, const GLint *v)
{
    int col = pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR;
    int n = (col || pname == GL_POSITION) ? 4 : pname == GL_SPOT_DIRECTION ? 3 : 1;
    float f[4] = { 0, 0, 0, 0 };
    for (int i = 0; i < n; i++) f[i] = col ? (float)((double)v[i] / 2147483647.0) : (float)v[i];
    glLightfv(light, pname, f);
}
PGLAPI void glGetLightfv(GLenum light, GLenum pname, GLfloat *v)
{
    CTX_OR_RETURN();
    if (light - GL_LIGHT0 >= MAX_LIGHTS) { pgl_error(GL_INVALID_ENUM); return; }
    gl_light *l = &C->a.light[light - GL_LIGHT0];
    switch (pname) {
    case GL_AMBIENT: memcpy(v, l->ambient, 16); break;
    case GL_DIFFUSE: memcpy(v, l->diffuse, 16); break;
    case GL_SPECULAR: memcpy(v, l->specular, 16); break;
    case GL_POSITION: memcpy(v, l->position, 16); break;
    case GL_SPOT_DIRECTION: memcpy(v, l->spot_dir, 12); break;
    case GL_SPOT_EXPONENT: *v = l->spot_exp; break;
    case GL_SPOT_CUTOFF: *v = l->spot_cutoff; break;
    case GL_CONSTANT_ATTENUATION: *v = l->att[0]; break;
    case GL_LINEAR_ATTENUATION: *v = l->att[1]; break;
    case GL_QUADRATIC_ATTENUATION: *v = l->att[2]; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetLightiv(GLenum light, GLenum pname, GLint *v) { float f[4] = { 0 }; glGetLightfv(light, pname, f); for (int i = 0; i < 4; i++) v[i] = (GLint)f[i]; }

PGLAPI void glLightModelfv(GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname == GL_LIGHT_MODEL_AMBIENT) memcpy(f, v, 16);
    DL(DL_LIGHTMODEL, 5, DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    NOBEGIN();
    switch (pname) {
    case GL_LIGHT_MODEL_AMBIENT: memcpy(C->a.lm_ambient, f, 16); break;
    case GL_LIGHT_MODEL_LOCAL_VIEWER: C->a.lm_local_viewer = f[0] != 0; break;
    case GL_LIGHT_MODEL_TWO_SIDE: C->a.lm_two_side = f[0] != 0; break;
    case GL_LIGHT_MODEL_COLOR_CONTROL: C->a.lm_color_control = (GLenum)f[0]; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glLightModelf(GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glLightModelfv(pname, f); }
PGLAPI void glLightModeli(GLenum pname, GLint v) { glLightModelf(pname, (float)v); }
PGLAPI void glLightModeliv(GLenum pname, const GLint *v)
{
    float f[4] = { (float)v[0], 0, 0, 0 };
    if (pname == GL_LIGHT_MODEL_AMBIENT) for (int i = 0; i < 4; i++) f[i] = (float)((double)v[i] / 2147483647.0);
    glLightModelfv(pname, f);
}

PGLAPI void glMaterialfv(GLenum face, GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname != GL_SHININESS) memcpy(f, v, 16);
    DL(DL_MATERIAL, 6, DI(face), DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK) { pgl_error(GL_INVALID_ENUM); return; }
    if (C->in_begin) pgl_imm_flush_for_state();
    for (int i = 0; i < 2; i++) {
        if (!(face == GL_FRONT_AND_BACK || (face == GL_FRONT) == (i == 0))) continue;
        gl_material *m = &C->a.mat[i];
        switch (pname) {
        case GL_AMBIENT: memcpy(m->ambient, f, 16); break;
        case GL_DIFFUSE: memcpy(m->diffuse, f, 16); break;
        case GL_AMBIENT_AND_DIFFUSE: memcpy(m->ambient, f, 16); memcpy(m->diffuse, f, 16); break;
        case GL_SPECULAR: memcpy(m->specular, f, 16); break;
        case GL_EMISSION: memcpy(m->emission, f, 16); break;
        case GL_SHININESS: m->shininess = pgl_clampf(f[0], 0, 128); break;
        case GL_COLOR_INDEXES: break;
        default: pgl_error(GL_INVALID_ENUM); return;
        }
    }
}
PGLAPI void glMaterialf(GLenum face, GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glMaterialfv(face, pname, f); }
PGLAPI void glMateriali(GLenum face, GLenum pname, GLint v) { glMaterialf(face, pname, (float)v); }
PGLAPI void glMaterialiv(GLenum face, GLenum pname, const GLint *v)
{
    float f[4] = { (float)v[0], 0, 0, 0 };
    if (pname != GL_SHININESS) for (int i = 0; i < 4; i++) f[i] = (float)((double)v[i] / 2147483647.0);
    glMaterialfv(face, pname, f);
}
PGLAPI void glGetMaterialfv(GLenum face, GLenum pname, GLfloat *v)
{
    CTX_OR_RETURN();
    gl_material *m = &C->a.mat[face == GL_BACK];
    switch (pname) {
    case GL_AMBIENT: memcpy(v, m->ambient, 16); break;
    case GL_DIFFUSE: memcpy(v, m->diffuse, 16); break;
    case GL_SPECULAR: memcpy(v, m->specular, 16); break;
    case GL_EMISSION: memcpy(v, m->emission, 16); break;
    case GL_SHININESS: *v = m->shininess; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetMaterialiv(GLenum face, GLenum pname, GLint *v) { float f[4] = { 0 }; glGetMaterialfv(face, pname, f); for (int i = 0; i < (pname == GL_SHININESS ? 1 : 4); i++) v[i] = (GLint)f[i]; }
PGLAPI void glColorMaterial(GLenum face, GLenum mode) { CTX_OR_RETURN(); DL(DL_COLORMATERIAL, 2, DI(face), DI(mode)); NOBEGIN(); C->a.cm_face = face; C->a.cm_mode = mode; if (C->a.color_material) pgl_color_material_update(C); }

/* ==== fog ================================================================ */
PGLAPI void glFogfv(GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname == GL_FOG_COLOR) memcpy(f, v, 16);
    DL(DL_FOG, 5, DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    NOBEGIN();
    switch (pname) {
    case GL_FOG_MODE: C->a.fog_mode = (GLenum)f[0]; break;
    case GL_FOG_DENSITY: C->a.fog_density = f[0]; break;
    case GL_FOG_START: C->a.fog_start = f[0]; break;
    case GL_FOG_END: C->a.fog_end = f[0]; break;
    case GL_FOG_COLOR: memcpy(C->a.fog_color, f, 16); break;
    case GL_FOG_COORD_SRC: C->a.fog_coord_src = (GLenum)f[0]; break;
    case GL_FOG_INDEX: break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glFogf(GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glFogfv(pname, f); }
PGLAPI void glFogi(GLenum pname, GLint v) { glFogf(pname, (float)v); }
PGLAPI void glFogiv(GLenum pname, const GLint *v)
{
    float f[4] = { (float)v[0], 0, 0, 0 };
    if (pname == GL_FOG_COLOR) for (int i = 0; i < 4; i++) f[i] = (float)((double)v[i] / 2147483647.0);
    glFogfv(pname, f);
}

/* ==== texture environment, coordinate generation, clip planes ============ */
PGLAPI void glTexEnvfv(GLenum target, GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname == GL_TEXTURE_ENV_COLOR) memcpy(f, v, 16);
    DL(DL_TEXENV, 6, DI(target), DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    NOBEGIN();
    if (C->a.active_unit >= MAX_TEX_UNITS) return;
    gl_texunit *u = &C->a.unit[C->a.active_unit];
    GLenum e = (GLenum)f[0];
    if (target == GL_TEXTURE_FILTER_CONTROL) { if (pname == GL_TEXTURE_LOD_BIAS) u->lod_bias = f[0]; return; }
    if (target == GL_POINT_SPRITE) return;
    if (target != GL_TEXTURE_ENV) { pgl_error(GL_INVALID_ENUM); return; }
    switch (pname) {
    case GL_TEXTURE_ENV_MODE: u->env_mode = e; break;
    case GL_TEXTURE_ENV_COLOR: memcpy(u->env_color, f, 16); break;
    case GL_COMBINE_RGB: u->combine_rgb = e; break;
    case GL_COMBINE_ALPHA: u->combine_a = e; break;
    case GL_SRC0_RGB: case GL_SRC1_RGB: case GL_SRC2_RGB: u->src_rgb[pname - GL_SRC0_RGB] = e; break;
    case GL_SRC0_ALPHA: case GL_SRC1_ALPHA: case GL_SRC2_ALPHA: u->src_a[pname - GL_SRC0_ALPHA] = e; break;
    case GL_OPERAND0_RGB: case GL_OPERAND1_RGB: case GL_OPERAND2_RGB: u->op_rgb[pname - GL_OPERAND0_RGB] = e; break;
    case GL_OPERAND0_ALPHA: case GL_OPERAND1_ALPHA: case GL_OPERAND2_ALPHA: u->op_a[pname - GL_OPERAND0_ALPHA] = e; break;
    case GL_RGB_SCALE: u->scale_rgb = f[0]; break;
    case GL_ALPHA_SCALE: u->scale_a = f[0]; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glTexEnvf(GLenum target, GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glTexEnvfv(target, pname, f); }
PGLAPI void glTexEnvi(GLenum target, GLenum pname, GLint v) { glTexEnvf(target, pname, (float)v); }
PGLAPI void glTexEnviv(GLenum target, GLenum pname, const GLint *v)
{
    float f[4] = { (float)v[0], 0, 0, 0 };
    if (pname == GL_TEXTURE_ENV_COLOR) for (int i = 0; i < 4; i++) f[i] = (float)((double)v[i] / 2147483647.0);
    glTexEnvfv(target, pname, f);
}
PGLAPI void glGetTexEnviv(GLenum target, GLenum pname, GLint *v)
{
    CTX_OR_RETURN(); (void)target;
    gl_texunit *u = &C->a.unit[C->a.active_unit < MAX_TEX_UNITS ? C->a.active_unit : 0];
    switch (pname) {
    case GL_TEXTURE_ENV_MODE: *v = (GLint)u->env_mode; break;
    case GL_COMBINE_RGB: *v = (GLint)u->combine_rgb; break;
    case GL_COMBINE_ALPHA: *v = (GLint)u->combine_a; break;
    default: *v = 0;
    }
}
PGLAPI void glGetTexEnvfv(GLenum target, GLenum pname, GLfloat *v)
{
    CTX_OR_RETURN();
    gl_texunit *u = &C->a.unit[C->a.active_unit < MAX_TEX_UNITS ? C->a.active_unit : 0];
    if (pname == GL_TEXTURE_ENV_COLOR) { memcpy(v, u->env_color, 16); return; }
    GLint i = 0; glGetTexEnviv(target, pname, &i); *v = (float)i;
}

PGLAPI void glTexGenfv(GLenum coord, GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname != GL_TEXTURE_GEN_MODE) memcpy(f, v, 16);
    DL(DL_TEXGEN, 6, DI(coord), DI(pname), DF(f[0]), DF(f[1]), DF(f[2]), DF(f[3]));
    NOBEGIN();
    if (coord - GL_S > 3 || C->a.active_unit >= MAX_TEX_UNITS) { pgl_error(GL_INVALID_ENUM); return; }
    gl_texunit *u = &C->a.unit[C->a.active_unit];
    int k = (int)(coord - GL_S);
    if (pname == GL_TEXTURE_GEN_MODE) u->gen_mode[k] = (GLenum)f[0];
    else if (pname == GL_OBJECT_PLANE) memcpy(u->obj_plane[k], f, 16);
    else if (pname == GL_EYE_PLANE) {
        /* p' = p * inverse(modelview) */
        float inv[16];
        mat_invert(inv, MTOP(&C->modelview));
        for (int c = 0; c < 4; c++) u->eye_plane[k][c] = f[0] * inv[c * 4] + f[1] * inv[c * 4 + 1] + f[2] * inv[c * 4 + 2] + f[3] * inv[c * 4 + 3];
    } else pgl_error(GL_INVALID_ENUM);
}
PGLAPI void glTexGenf(GLenum coord, GLenum pname, GLfloat v) { float f[4] = { v, 0, 0, 0 }; glTexGenfv(coord, pname, f); }
PGLAPI void glTexGeni(GLenum coord, GLenum pname, GLint v) { glTexGenf(coord, pname, (float)v); }
PGLAPI void glTexGend(GLenum coord, GLenum pname, GLdouble v) { glTexGenf(coord, pname, (float)v); }
PGLAPI void glTexGeniv(GLenum coord, GLenum pname, const GLint *v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (pname != GL_TEXTURE_GEN_MODE) for (int i = 1; i < 4; i++) f[i] = (float)v[i]; glTexGenfv(coord, pname, f); }
PGLAPI void glTexGendv(GLenum coord, GLenum pname, const GLdouble *v) { float f[4] = { (float)v[0], 0, 0, 0 }; if (pname != GL_TEXTURE_GEN_MODE) for (int i = 1; i < 4; i++) f[i] = (float)v[i]; glTexGenfv(coord, pname, f); }

PGLAPI void glClipPlane(GLenum plane, const GLdouble *eq)
{
    CTX_OR_RETURN();
    DL(DL_CLIPPLANE, 5, DI(plane), DF(eq[0]), DF(eq[1]), DF(eq[2]), DF(eq[3]));
    NOBEGIN();
    if (plane - GL_CLIP_PLANE0 >= MAX_CLIP) { pgl_error(GL_INVALID_ENUM); return; }
    float inv[16], f[4] = { (float)eq[0], (float)eq[1], (float)eq[2], (float)eq[3] };
    mat_invert(inv, MTOP(&C->modelview));
    for (int c = 0; c < 4; c++) C->a.clip_plane[plane - GL_CLIP_PLANE0][c] = f[0] * inv[c * 4] + f[1] * inv[c * 4 + 1] + f[2] * inv[c * 4 + 2] + f[3] * inv[c * 4 + 3];
}
PGLAPI void glGetClipPlane(GLenum plane, GLdouble *eq) { CTX_OR_RETURN(); if (plane - GL_CLIP_PLANE0 >= MAX_CLIP) return; for (int i = 0; i < 4; i++) eq[i] = C->a.clip_plane[plane - GL_CLIP_PLANE0][i]; }

/* ==== the generator ====================================================== */
typedef struct { char *s; size_t n, cap; } sbuf;
static void sb(sbuf *b, const char *fmt, ...)
{
    char t[1024];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    int n = pgl_vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof t) n = sizeof t - 1;
    if (b->n + (size_t)n + 1 > b->cap) { b->cap = (b->n + (size_t)n + 1) * 2 + 1024; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, t, (size_t)n + 1);
    b->n += (size_t)n;
}

const char *pgl_ff_default_vs(void)
{
    return "#version 120\nvoid main() {\n gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n gl_FrontColor = gl_Color; gl_BackColor = gl_Color;\n"
           " gl_FrontSecondaryColor = gl_SecondaryColor; gl_BackSecondaryColor = gl_SecondaryColor;\n"
           " gl_TexCoord[0] = gl_TextureMatrix[0] * gl_MultiTexCoord0; gl_TexCoord[1] = gl_TextureMatrix[1] * gl_MultiTexCoord1;\n"
           " gl_TexCoord[2] = gl_TextureMatrix[2] * gl_MultiTexCoord2; gl_TexCoord[3] = gl_TextureMatrix[3] * gl_MultiTexCoord3;\n"
           " gl_FogFragCoord = abs((gl_ModelViewMatrix * gl_Vertex).z);\n}\n";
}
const char *pgl_ff_default_fs(void) { return "#version 120\nvoid main() { gl_FragColor = gl_Color; }\n"; }

/* what the key records per texture unit */
typedef struct { u8 tgt, base, env, gen[4], texmat, comb_rgb, comb_a, src_rgb[3], src_a[3], op_rgb[3], op_a[3], scale_rgb, scale_a; } ff_unit;
typedef struct {
    u8 lighting, local_viewer, two_side, sep_spec, color_material, cm_face, cm_mode, normalize, rescale, fog, fog_mode, fog_coord, color_sum, clip, flat_dummy;
    u8 light[MAX_LIGHTS];             /* bit 0 on, 1 positional, 2 spot, 3 attenuated */
    ff_unit unit[MAX_TEX_UNITS];
} ff_state;

static u8 e8(GLenum e)                 /* a compact code for the enums a key needs */
{
    switch (e) {
    case GL_MODULATE: return 1; case GL_REPLACE: return 2; case GL_DECAL: return 3; case GL_BLEND: return 4; case GL_ADD: return 5; case GL_COMBINE: return 6;
    case GL_ADD_SIGNED: return 7; case GL_INTERPOLATE: return 8; case GL_SUBTRACT: return 9; case GL_DOT3_RGB: return 10; case GL_DOT3_RGBA: return 11;
    case GL_TEXTURE: return 12; case GL_CONSTANT: return 13; case GL_PRIMARY_COLOR: return 14; case GL_PREVIOUS: return 15;
    case GL_SRC_COLOR: return 16; case GL_ONE_MINUS_SRC_COLOR: return 17; case GL_SRC_ALPHA: return 18; case GL_ONE_MINUS_SRC_ALPHA: return 19;
    case GL_EYE_LINEAR: return 20; case GL_OBJECT_LINEAR: return 21; case GL_SPHERE_MAP: return 22; case GL_REFLECTION_MAP: return 23; case GL_NORMAL_MAP: return 24;
    case GL_LINEAR: return 25; case GL_EXP: return 26; case GL_EXP2: return 27;
    case GL_RGB: return 30; case GL_RGBA: return 31; case GL_ALPHA: return 32; case GL_LUMINANCE: return 33; case GL_LUMINANCE_ALPHA: return 34; case GL_INTENSITY: return 35;
    case GL_RED: return 36; case GL_RG: return 37; case GL_DEPTH_COMPONENT: return 38; case GL_DEPTH_STENCIL: return 39;
    case GL_AMBIENT: return 40; case GL_DIFFUSE: return 41; case GL_SPECULAR: return 42; case GL_EMISSION: return 43; case GL_AMBIENT_AND_DIFFUSE: return 44;
    case GL_FRONT: return 45; case GL_BACK: return 46; case GL_FRONT_AND_BACK: return 47;
    }
    if (e >= GL_TEXTURE0 && e < GL_TEXTURE0 + 8) return (u8)(50 + e - GL_TEXTURE0);
    return 0;
}

static int is_identity(const float *m)
{
    static const float id[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    return !memcmp(m, id, sizeof id);
}

static void ff_collect(gl_context *c, ff_state *k)
{
    gl_attribs *a = &c->a;
    memset(k, 0, sizeof *k);
    k->lighting = a->lighting;
    if (a->lighting) {
        k->local_viewer = a->lm_local_viewer; k->two_side = a->lm_two_side; k->sep_spec = a->lm_color_control == GL_SEPARATE_SPECULAR_COLOR;
        k->color_material = a->color_material;
        if (a->color_material) { k->cm_face = e8(a->cm_face); k->cm_mode = e8(a->cm_mode); }
        k->normalize = a->normalize; k->rescale = a->rescale_normal;
        for (int i = 0; i < MAX_LIGHTS; i++) {
            const gl_light *l = &a->light[i];
            if (!l->enabled) continue;
            k->light[i] = (u8)(1 | (l->position[3] != 0 ? 2 : 0) | (l->spot_cutoff != 180.0f ? 4 : 0) | ((l->att[0] != 1 || l->att[1] != 0 || l->att[2] != 0) ? 8 : 0));
        }
    } else k->color_sum = a->color_sum;
    if (a->fog) { k->fog = 1; k->fog_mode = e8(a->fog_mode); k->fog_coord = a->fog_coord_src == GL_FOG_COORD; }
    for (int i = 0; i < MAX_CLIP; i++) if (a->clip_enabled[i]) k->clip |= (u8)(1 << i);
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        const gl_texunit *u = &a->unit[i];
        static const int prio[] = { PGL_TEX_CUBE, PGL_TEX_3D, PGL_TEX_RECT, PGL_TEX_2D, PGL_TEX_1D };
        int tgt = -1;
        for (int q = 0; q < 5; q++) if (u->enabled[prio[q]]) { tgt = prio[q]; break; }
        if (tgt < 0) continue;
        gl_texture *t = pgl_tex_bound(i, tgt);
        if (!t || !pgl_tex_complete(t)) continue;
        ff_unit *f = &k->unit[i];
        f->tgt = (u8)(tgt + 1); f->base = e8(t->base_format); f->env = e8(u->env_mode);
        int needn = 0;
        for (int q = 0; q < 4; q++) if (u->gen[q]) { f->gen[q] = e8(u->gen_mode[q]); if (f->gen[q] >= 22) needn = 1; }
        if (needn) { k->normalize |= (u8)(a->normalize ? 1 : 0); k->rescale |= a->rescale_normal; }
        f->texmat = !is_identity(MTOP(&c->texmat[i]));
        if (u->env_mode == GL_COMBINE) {
            f->comb_rgb = e8(u->combine_rgb); f->comb_a = e8(u->combine_a);
            for (int q = 0; q < 3; q++) { f->src_rgb[q] = e8(u->src_rgb[q]); f->src_a[q] = e8(u->src_a[q]); f->op_rgb[q] = e8(u->op_rgb[q]); f->op_a[q] = e8(u->op_a[q]); }
            f->scale_rgb = (u8)u->scale_rgb; f->scale_a = (u8)u->scale_a;
        }
    }
}

static void gen_light_side(sbuf *v, const ff_state *k, int back)
{
    const char *mat = back ? "gl_BackMaterial" : "gl_FrontMaterial";
    int cm = k->color_material && (k->cm_face == e8(GL_FRONT_AND_BACK) || (k->cm_face == e8(GL_BACK)) == back);
    int cma = cm && (k->cm_mode == e8(GL_AMBIENT) || k->cm_mode == e8(GL_AMBIENT_AND_DIFFUSE));
    int cmd = cm && (k->cm_mode == e8(GL_DIFFUSE) || k->cm_mode == e8(GL_AMBIENT_AND_DIFFUSE));
    int cms = cm && k->cm_mode == e8(GL_SPECULAR), cme = cm && k->cm_mode == e8(GL_EMISSION);
    sb(v, " {\n  vec3 N = %s;\n", back ? "-n" : "n");
    sb(v, "  vec4 ma = %s; vec4 md = %s; vec4 ms = %s; vec4 me = %s;\n", cma ? "gl_Color" : (back ? "gl_BackMaterial.ambient" : "gl_FrontMaterial.ambient"),
       cmd ? "gl_Color" : (back ? "gl_BackMaterial.diffuse" : "gl_FrontMaterial.diffuse"), cms ? "gl_Color" : (back ? "gl_BackMaterial.specular" : "gl_FrontMaterial.specular"),
       cme ? "gl_Color" : (back ? "gl_BackMaterial.emission" : "gl_FrontMaterial.emission"));
    sb(v, "  vec3 col = me.rgb + ma.rgb * gl_LightModel.ambient.rgb; vec3 spec = vec3(0.0);\n");
    for (int i = 0; i < MAX_LIGHTS; i++) {
        int f = k->light[i];
        if (!(f & 1)) continue;
        sb(v, "  {\n   vec3 L; float att = 1.0;\n");
        if (f & 2) {
            sb(v, "   L = gl_LightSource[%d].position.xyz - ec.xyz * gl_LightSource[%d].position.w; float d = length(L); L = L / d;\n", i, i);
            if (f & 8) sb(v, "   att = 1.0 / (gl_LightSource[%d].constantAttenuation + gl_LightSource[%d].linearAttenuation * d + gl_LightSource[%d].quadraticAttenuation * d * d);\n", i, i, i);
        } else sb(v, "   L = normalize(gl_LightSource[%d].position.xyz);\n", i);
        if (f & 4) sb(v, "   float sd = dot(-L, normalize(gl_LightSource[%d].spotDirection));\n   if (sd < gl_LightSource[%d].spotCosCutoff) att = 0.0; else att *= pow(max(sd, 0.0), gl_LightSource[%d].spotExponent);\n", i, i, i);
        sb(v, "   float nl = max(dot(N, L), 0.0);\n");
        sb(v, "   vec3 H = normalize(L + %s);\n", k->local_viewer ? "eyev" : "vec3(0.0, 0.0, 1.0)");
        sb(v, "   float nh = max(dot(N, H), 0.0);\n   float pf = 0.0; if (nl > 0.0) pf = pow(nh, %s.shininess);\n", mat);
        sb(v, "   col += att * (ma.rgb * gl_LightSource[%d].ambient.rgb + nl * md.rgb * gl_LightSource[%d].diffuse.rgb);\n", i, i);
        sb(v, "   spec += att * pf * ms.rgb * gl_LightSource[%d].specular.rgb;\n  }\n", i);
    }
    if (k->sep_spec) sb(v, "  %s = vec4(clamp(col, 0.0, 1.0), clamp(md.a, 0.0, 1.0)); %s = vec4(clamp(spec, 0.0, 1.0), 0.0);\n", back ? "gl_BackColor" : "gl_FrontColor", back ? "gl_BackSecondaryColor" : "gl_FrontSecondaryColor");
    else sb(v, "  %s = vec4(clamp(col + spec, 0.0, 1.0), clamp(md.a, 0.0, 1.0));\n", back ? "gl_BackColor" : "gl_FrontColor");
    sb(v, " }\n");
}

static const char *comb_src(u8 src, int unit, int alpha, char *buf)
{
    if (src == e8(GL_TEXTURE)) pgl_snprintf(buf, 32, "t%d", unit);
    else if (src == e8(GL_CONSTANT)) pgl_snprintf(buf, 32, "gl_TextureEnvColor[%d]", unit);
    else if (src == e8(GL_PRIMARY_COLOR)) pgl_snprintf(buf, 32, "gl_Color");
    else if (src >= 50 && src < 58) pgl_snprintf(buf, 32, "t%d", src - 50);
    else pgl_snprintf(buf, 32, "c");
    (void)alpha;
    return buf;
}
static void comb_arg(sbuf *f, const ff_unit *u, int unit, int i, int alpha)
{
    char b[32];
    u8 op = alpha ? u->op_a[i] : u->op_rgb[i];
    const char *s = comb_src(alpha ? u->src_a[i] : u->src_rgb[i], unit, alpha, b);
    if (alpha) { if (op == e8(GL_ONE_MINUS_SRC_ALPHA)) sb(f, "(1.0 - %s.a)", s); else sb(f, "%s.a", s); }
    else if (op == e8(GL_ONE_MINUS_SRC_COLOR)) sb(f, "(vec3(1.0) - %s.rgb)", s);
    else if (op == e8(GL_SRC_ALPHA)) sb(f, "vec3(%s.a)", s);
    else if (op == e8(GL_ONE_MINUS_SRC_ALPHA)) sb(f, "vec3(1.0 - %s.a)", s);
    else sb(f, "%s.rgb", s);
}
static void comb_expr(sbuf *f, const ff_unit *u, int unit, int alpha)
{
    u8 m = alpha ? u->comb_a : u->comb_rgb;
    #define A(i) comb_arg(f, u, unit, i, alpha)
    if (m == e8(GL_REPLACE)) A(0);
    else if (m == e8(GL_ADD)) { A(0); sb(f, " + "); A(1); }
    else if (m == e8(GL_ADD_SIGNED)) { A(0); sb(f, " + "); A(1); sb(f, " - %s", alpha ? "0.5" : "vec3(0.5)"); }
    else if (m == e8(GL_SUBTRACT)) { A(0); sb(f, " - "); A(1); }
    else if (m == e8(GL_INTERPOLATE)) { sb(f, "mix("); A(1); sb(f, ", "); A(0); sb(f, ", "); A(2); sb(f, ")"); }
    else if ((m == e8(GL_DOT3_RGB) || m == e8(GL_DOT3_RGBA)) && !alpha) { sb(f, "vec3(4.0 * dot("); A(0); sb(f, " - vec3(0.5), "); A(1); sb(f, " - vec3(0.5)))"); }
    else { A(0); sb(f, " * "); A(1); }
    #undef A
}

static gl_program *ff_build(gl_context *c, const ff_state *k)
{
    sbuf v = { 0 }, f = { 0 };
    int need_n = k->lighting, need_ec = k->lighting || k->fog || k->clip;
    for (int i = 0; i < MAX_TEX_UNITS; i++) for (int q = 0; q < 4; q++) { if (k->unit[i].gen[q] >= 22) need_n = 1; if (k->unit[i].gen[q]) need_ec = 1; }
    /* ---- vertex ---- */
    sb(&v, "#version 120\nvoid main() {\n gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n");
    if (need_ec) sb(&v, " vec4 ec = gl_ModelViewMatrix * gl_Vertex;\n");
    if (need_n) {
        sb(&v, " vec3 n = gl_NormalMatrix * gl_Normal;\n");
        if (k->normalize) sb(&v, " n = normalize(n);\n"); else if (k->rescale) sb(&v, " n = n * gl_NormalScale;\n");
    }
    if (k->lighting) {
        if (k->local_viewer) sb(&v, " vec3 eyev = -normalize(ec.xyz);\n");
        gen_light_side(&v, k, 0);
        if (k->two_side) gen_light_side(&v, k, 1);
    } else {
        sb(&v, " gl_FrontColor = gl_Color;\n");
        if (k->color_sum) sb(&v, " gl_FrontSecondaryColor = gl_SecondaryColor;\n");
    }
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        const ff_unit *u = &k->unit[i];
        if (!u->tgt) continue;
        sb(&v, " {\n  vec4 tc = gl_MultiTexCoord%d;\n", i);
        int sphere = 0, refl = 0;
        for (int q = 0; q < 4; q++) { if (u->gen[q] == e8(GL_SPHERE_MAP)) sphere = 1; if (u->gen[q] == e8(GL_REFLECTION_MAP)) refl = 1; }
        if (sphere || refl) sb(&v, "  vec3 rr = reflect(normalize(ec.xyz), n);\n");
        if (sphere) sb(&v, "  float mm = 2.0 * sqrt(rr.x * rr.x + rr.y * rr.y + (rr.z + 1.0) * (rr.z + 1.0));\n");
        for (int q = 0; q < 4; q++) {
            char cc = "xyzw"[q], pl = "STRQ"[q];
            if (u->gen[q] == e8(GL_OBJECT_LINEAR)) sb(&v, "  tc.%c = dot(gl_Vertex, gl_ObjectPlane%c[%d]);\n", cc, pl, i);
            else if (u->gen[q] == e8(GL_EYE_LINEAR)) sb(&v, "  tc.%c = dot(ec, gl_EyePlane%c[%d]);\n", cc, pl, i);
            else if (u->gen[q] == e8(GL_SPHERE_MAP) && q < 2) sb(&v, "  tc.%c = rr.%c / mm + 0.5;\n", cc, cc);
            else if (u->gen[q] == e8(GL_REFLECTION_MAP) && q < 3) sb(&v, "  tc.%c = rr.%c;\n", cc, cc);
            else if (u->gen[q] == e8(GL_NORMAL_MAP) && q < 3) sb(&v, "  tc.%c = n.%c;\n", cc, cc);
        }
        if (u->texmat) sb(&v, "  gl_TexCoord[%d] = gl_TextureMatrix[%d] * tc;\n }\n", i, i);
        else sb(&v, "  gl_TexCoord[%d] = tc;\n }\n", i);
    }
    if (k->fog) sb(&v, k->fog_coord ? " gl_FogFragCoord = gl_FogCoord;\n" : " gl_FogFragCoord = abs(ec.z);\n");
    for (int i = 0; i < MAX_CLIP; i++) if (k->clip & (1 << i)) sb(&v, " gl_ClipDistance[%d] = dot(ec, gl_ClipPlane[%d]);\n", i, i);
    sb(&v, "}\n");

    /* ---- fragment ---- */
    sb(&f, "#version 120\n");
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        const ff_unit *u = &k->unit[i];
        if (!u->tgt) continue;
        static const char *st[] = { "sampler1D", "sampler2D", "sampler3D", "samplerCube", "sampler2DRect" };
        sb(&f, "uniform %s pgl_Tex%d;\n", st[u->tgt - 1], i);
    }
    sb(&f, "void main() {\n vec4 c = gl_Color;\n");
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        const ff_unit *u = &k->unit[i];
        if (!u->tgt) continue;
        int tgt = u->tgt - 1;
        if (tgt == PGL_TEX_CUBE) sb(&f, " vec4 t%d = textureCube(pgl_Tex%d, gl_TexCoord[%d].xyz);\n", i, i, i);
        else if (tgt == PGL_TEX_1D) sb(&f, " vec4 t%d = texture1D(pgl_Tex%d, gl_TexCoord[%d].x / gl_TexCoord[%d].w);\n", i, i, i, i);
        else if (tgt == PGL_TEX_RECT) sb(&f, " vec4 t%d = texture2DRect(pgl_Tex%d, gl_TexCoord[%d].xy / gl_TexCoord[%d].w);\n", i, i, i, i);
        else sb(&f, " vec4 t%d = texture2DProj(pgl_Tex%d, gl_TexCoord[%d]);\n", i, i, i);
    }
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        const ff_unit *u = &k->unit[i];
        if (!u->tgt) continue;
        int has_rgb = u->base != e8(GL_ALPHA), has_a = u->base == e8(GL_ALPHA) || u->base == e8(GL_LUMINANCE_ALPHA) || u->base == e8(GL_INTENSITY) || u->base == e8(GL_RGBA);
        int inten = u->base == e8(GL_INTENSITY);
        if (u->env == e8(GL_REPLACE)) { if (has_rgb) sb(&f, " c.rgb = t%d.rgb;\n", i); if (has_a) sb(&f, " c.a = t%d.a;\n", i); }
        else if (u->env == e8(GL_DECAL)) { if (u->base == e8(GL_RGBA)) sb(&f, " c.rgb = mix(c.rgb, t%d.rgb, t%d.a);\n", i, i); else if (u->base == e8(GL_RGB)) sb(&f, " c.rgb = t%d.rgb;\n", i); }
        else if (u->env == e8(GL_BLEND)) {
            if (has_rgb) sb(&f, " c.rgb = mix(c.rgb, gl_TextureEnvColor[%d].rgb, t%d.rgb);\n", i, i);
            if (inten) sb(&f, " c.a = mix(c.a, gl_TextureEnvColor[%d].a, t%d.a);\n", i, i); else if (has_a) sb(&f, " c.a *= t%d.a;\n", i);
        } else if (u->env == e8(GL_ADD)) {
            if (has_rgb) sb(&f, " c.rgb = min(c.rgb + t%d.rgb, vec3(1.0));\n", i);
            if (inten) sb(&f, " c.a = min(c.a + t%d.a, 1.0);\n", i); else if (has_a) sb(&f, " c.a *= t%d.a;\n", i);
        } else if (u->env == e8(GL_COMBINE)) {
            sb(&f, " {\n  vec3 r3 = "); comb_expr(&f, u, i, 0);
            sb(&f, ";\n  float a1 = "); comb_expr(&f, u, i, 1);
            sb(&f, ";\n");
            if (u->comb_rgb == e8(GL_DOT3_RGBA)) sb(&f, "  a1 = r3.x;\n");
            sb(&f, "  c = clamp(vec4(r3 * %d.0, a1 * %d.0), 0.0, 1.0);\n }\n", u->scale_rgb ? u->scale_rgb : 1, u->scale_a ? u->scale_a : 1);
        } else { if (has_rgb) sb(&f, " c.rgb *= t%d.rgb;\n", i); if (has_a) sb(&f, " c.a *= t%d.a;\n", i); }
    }
    if ((k->lighting && k->sep_spec) || k->color_sum) sb(&f, " c.rgb = min(c.rgb + gl_SecondaryColor.rgb, vec3(1.0));\n");
    if (k->fog) {
        if (k->fog_mode == e8(GL_LINEAR)) sb(&f, " float fg = (gl_Fog.end - gl_FogFragCoord) * gl_Fog.scale;\n");
        else if (k->fog_mode == e8(GL_EXP2)) sb(&f, " float fg = exp(-(gl_Fog.density * gl_FogFragCoord) * (gl_Fog.density * gl_FogFragCoord));\n");
        else sb(&f, " float fg = exp(-gl_Fog.density * gl_FogFragCoord);\n");
        sb(&f, " c.rgb = mix(gl_Fog.color.rgb, c.rgb, clamp(fg, 0.0, 1.0));\n");
    }
    sb(&f, " gl_FragColor = c;\n}\n");

    /* ---- compile + link ---- */
    gl_program *p = pgl_zalloc(sizeof *p);
    p->kind = 2;
    char *l1 = NULL, *l2 = NULL, *l3 = NULL;
    glsl_shader *vs = glsl_compile(GLSL_VERTEX, v.s, &l1), *fs = glsl_compile(GLSL_FRAGMENT, f.s, &l2);
    if (vs && fs) p->gp = glsl_link(vs, fs, NULL, NULL, &l3);
    if (!p->gp) plat_log("[opengl] internal: fixed-function shader failed:\n%s%s%s\n--- vs ---\n%s\n--- fs ---\n%s\n", l1 ? l1 : "", l2 ? l2 : "", l3 ? l3 : "", v.s, f.s);
    glsl_shader_free(vs); glsl_shader_free(fs);
    free(l1); free(l2); free(l3); free(v.s); free(f.s);
    if (!p->gp) { free(p); return NULL; }
    p->drv = c->drv->program_create(c->drv, p->gp);
    p->uvals = pgl_zalloc(sizeof(float[4]) * (size_t)(p->gp->nslots + 1));
    for (int i = 0; i < p->gp->nuniforms; i++) {
        const pgl_uniform *u = &p->gp->uniforms[i];
        if (u->base == 3 && !strncmp(u->name, "pgl_Tex", 7)) p->uvals[u->slot][0] = (float)(u->name[7] - '0');
    }
    p->linked = 1;
    return p;
}

gl_program *pgl_ff_program(gl_context *c)
{
    ff_key key;
    ff_state st;
    _Static_assert(sizeof(ff_state) <= sizeof(ff_key), "ff_key too small");
    ff_collect(c, &st);
    memset(&key, 0, sizeof key);
    memcpy(&key, &st, sizeof st);
    c->ff_clock++;
    for (int i = 0; i < c->nff; i++) if (!memcmp(&c->ff[i].key, &key, sizeof key)) { c->ff[i].used = c->ff_clock; return c->ff[i].prog; }
    gl_program *p = ff_build(c, &st);
    int slot;
    if (c->nff < (int)PGL_COUNT(c->ff)) slot = c->nff++;
    else {
        slot = 0;
        for (int i = 1; i < c->nff; i++) if (c->ff[i].used < c->ff[slot].used) slot = i;
        if (c->ff[slot].prog) { gl_program *o = c->ff[slot].prog; c->drv->program_destroy(c->drv, o->drv); glsl_program_free(o->gp); free(o->uvals); free(o); }
    }
    c->ff[slot].key = key; c->ff[slot].prog = p; c->ff[slot].used = c->ff_clock;
    return p;
}

void pgl_ff_free(gl_context *c)
{
    for (int i = 0; i < c->nff; i++) {
        gl_program *o = c->ff[i].prog;
        if (!o) continue;
        c->drv->program_destroy(c->drv, o->drv); glsl_program_free(o->gp); free(o->uvals); free(o);
    }
    c->nff = 0;
}
