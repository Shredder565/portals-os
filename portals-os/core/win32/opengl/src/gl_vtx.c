/*
 * gl_vtx.c - vertex specification and drawing: current attributes and
 * immediate mode (glBegin/glEnd), buffer objects, vertex arrays and vertex
 * array objects, the glDraw* family, and the translation of the context's
 * state into the driver's state block (pgl_build_state).
 */
#include "gl_ctx.h"

/* ==== state block ======================================================== */
void pgl_fb_images(gl_context *c, gl_framebuffer *fb, pgl_draw_state *ds)
{
    int w = 0, h = 0, any = 0;
    memset(ds->color, 0, sizeof ds->color);
    ds->depth = NULL;
    if (!fb) {
        if (c->a.draw_buffer != GL_NONE) ds->color[0] = c->win_color;
        ds->depth = c->win_depth;
        w = c->win_w; h = c->win_h; any = c->win_color != NULL;
    } else {
        for (int i = 0; i < fb->ndrawbuf && i < PGL_MAX_DRAWBUFS; i++) {
            GLenum b = fb->drawbuf[i];
            if (b >= GL_COLOR_ATTACHMENT0 && b < GL_COLOR_ATTACHMENT0 + PGL_MAX_DRAWBUFS) ds->color[i] = pgl_attach_image(&fb->color[b - GL_COLOR_ATTACHMENT0]);
        }
        drv_image *d = pgl_attach_image(&fb->depth);
        if (!d) d = pgl_attach_image(&fb->stencil);
        ds->depth = d;
        extern void pgl_attach_size(const gl_attach *a, int *w, int *h);
        for (int i = 0; i < PGL_MAX_DRAWBUFS + 2; i++) {
            const gl_attach *at = i < PGL_MAX_DRAWBUFS ? &fb->color[i] : i == PGL_MAX_DRAWBUFS ? &fb->depth : &fb->stencil;
            if (!pgl_attach_image(at)) continue;
            int iw, ih;
            pgl_attach_size(at, &iw, &ih);
            if (!any || iw < w) w = iw;
            if (!any || ih < h) h = ih;
            any = 1;
        }
    }
    ds->fb_width = any ? w : 0; ds->fb_height = any ? h : 0;
}

int pgl_build_state(gl_context *c, pgl_draw_state *ds, gl_program *prog)
{
    gl_attribs *a = &c->a;
    memset(ds, 0, sizeof *ds);
    pgl_fb_images(c, c->draw_fbo, ds);
    if (ds->fb_width <= 0 || ds->fb_height <= 0) return 0;
    ds->vp_x = (float)a->viewport[0]; ds->vp_y = (float)a->viewport[1]; ds->vp_w = (float)a->viewport[2]; ds->vp_h = (float)a->viewport[3];
    ds->depth_near = a->depth_near; ds->depth_far = a->depth_far;
    ds->scissor_on = a->scissor_test;
    memcpy(ds->scissor, a->scissor, sizeof ds->scissor);
    ds->cull = a->cull_face ? (a->cull_mode == GL_FRONT ? 1 : a->cull_mode == GL_BACK ? 2 : 3) : 0;
    ds->front_ccw = a->front_face == GL_CCW;
    ds->flatshade = a->shade_model == GL_FLAT;
    ds->poly_front = (u16)a->poly_mode[0]; ds->poly_back = (u16)a->poly_mode[1];
    ds->offset_fill = a->offset_fill; ds->offset_line = a->offset_line; ds->offset_point = a->offset_point;
    ds->offset_factor = a->offset_factor; ds->offset_units = a->offset_units;
    ds->point_size = a->point_size; ds->line_width = a->line_width;
    ds->point_sprite = a->point_sprite || c->core_profile; ds->program_point_size = a->program_point_size && c->program;
    ds->depth_clamp = a->depth_clamp;
    ds->alpha_test = a->alpha_test && !c->core_profile; ds->alpha_func = (u16)a->alpha_func; ds->alpha_ref = a->alpha_ref;
    ds->depth_test = a->depth_test; ds->depth_write = a->depth_mask; ds->depth_func = (u16)a->depth_func;
    ds->stencil_test = a->stencil_test; ds->stencil[0] = a->stencil[0]; ds->stencil[1] = a->stencil[1];
    ds->blend = a->blend;
    ds->blend_src_rgb = (u16)a->blend_src_rgb; ds->blend_dst_rgb = (u16)a->blend_dst_rgb; ds->blend_src_a = (u16)a->blend_src_a; ds->blend_dst_a = (u16)a->blend_dst_a;
    ds->blend_eq_rgb = (u16)a->blend_eq_rgb; ds->blend_eq_a = (u16)a->blend_eq_a;
    memcpy(ds->blend_color, a->blend_color, sizeof ds->blend_color);
    ds->logic_op_on = a->logic_op; ds->logic_op = (u16)a->logic_op_mode;
    ds->color_mask = (u8)(a->color_mask[0] | a->color_mask[1] << 1 | a->color_mask[2] << 2 | a->color_mask[3] << 3);
    if (!prog) return 1;
    const glsl_program *gp = prog->gp;
    ds->two_side = c->program ? a->vp_two_side : (a->lighting && a->lm_two_side);
    if (gp->clipdist_reg >= 0) for (int i = 0; i < MAX_CLIP; i++) if (a->clip_enabled[i]) ds->clip_planes |= (u8)(1 << i);
    pgl_fill_state_uniforms(c, prog);
    ds->program = prog->drv; ds->uniforms = (const float (*)[4])prog->uvals; ds->nslots = gp->nslots;
    for (int i = 0; i < gp->nuniforms; i++) {
        const pgl_uniform *u = &gp->uniforms[i];
        if (u->base != 3) continue;
        for (int e = 0; e < u->size; e++) {
            int unit = (int)prog->uvals[u->slot + e * u->stride][0];
            if (unit < 0 || unit >= MAX_IMAGE_UNITS) continue;
            gl_texture *t = pgl_tex_bound(unit, u->sampler_target & 15);
            if (!t || !pgl_tex_complete(t)) continue;
            ds->tex[unit] = t->drv;
            ds->samp[unit] = t->samp;
            if (unit < MAX_TEX_UNITS) ds->samp[unit].lod_bias += a->unit[unit].lod_bias;
        }
    }
    return 1;
}

static void draw_common(GLenum mode, int count, const u32 *idx, int nverts, const float (*const *streams)[4], int instance, int vid_base)
{
    gl_context *c = C;
    if (c->render_mode != GL_RENDER || count <= 0) return;
    gl_program *prog = c->program;
    if (!prog || !prog->linked) { if (c->core_profile) return; prog = pgl_ff_program(c); }
    if (!prog || !prog->gp) return;
    pgl_draw_state ds;
    if (!pgl_build_state(c, &ds, prog)) return;
    pgl_draw dr;
    memset(&dr, 0, sizeof dr);
    dr.mode = mode; dr.count = count; dr.indices = idx; dr.nverts = nverts; dr.instance_id = instance; dr.vertex_id_base = vid_base;
    for (int i = 0; i < PGL_ATTR_VERTEXID; i++) { dr.attr[i] = streams[i]; memcpy(dr.attr_const[i], c->a.cur[i], 16); }
    c->drv->draw(c->drv, &ds, &dr);
}

/* GL_COLOR_MATERIAL: the current colour is also written into the material state it tracks */
void pgl_color_material_update(gl_context *c)
{
    const float *col = c->a.cur[PGL_ATTR_COLOR];
    for (int i = 0; i < 2; i++) {
        if (!(c->a.cm_face == GL_FRONT_AND_BACK || (c->a.cm_face == GL_FRONT) == (i == 0))) continue;
        gl_material *m = &c->a.mat[i];
        switch (c->a.cm_mode) {
        case GL_AMBIENT: memcpy(m->ambient, col, 16); break;
        case GL_DIFFUSE: memcpy(m->diffuse, col, 16); break;
        case GL_AMBIENT_AND_DIFFUSE: memcpy(m->ambient, col, 16); memcpy(m->diffuse, col, 16); break;
        case GL_SPECULAR: memcpy(m->specular, col, 16); break;
        case GL_EMISSION: memcpy(m->emission, col, 16); break;
        }
    }
}

/* ==== current attributes and immediate mode ============================== */
static void imm_grow(gl_context *c, int need)
{
    if (need <= c->imm_cap) return;
    int nc = c->imm_cap ? c->imm_cap * 2 : 256;
    while (nc < need) nc *= 2;
    for (int i = 0; i < PGL_ATTR_VERTEXID; i++) if (c->imm[i] || i == 0) c->imm[i] = realloc(c->imm[i], sizeof(float[4]) * (size_t)nc);
    c->imm_cap = nc;
}

static void set_attr(int slot, float x, float y, float z, float w)
{
    gl_context *c = C;
    if (!c) return;
    DL(DL_ATTR, 5, DI(slot), DF(x), DF(y), DF(z), DF(w));
    float *cur = c->a.cur[slot];
    if (c->in_begin && !(c->imm_active & (1u << slot))) {
        if (!c->imm[slot]) c->imm[slot] = malloc(sizeof(float[4]) * (size_t)(c->imm_cap ? c->imm_cap : 1));
        for (int i = 0; i < c->imm_n; i++) memcpy(c->imm[slot][i], cur, 16);
        c->imm_active |= 1u << slot;
    }
    cur[0] = x; cur[1] = y; cur[2] = z; cur[3] = w;
    if (slot == PGL_ATTR_COLOR && c->a.color_material) pgl_color_material_update(c);
}

static void vertex(float x, float y, float z, float w)
{
    gl_context *c = C;
    if (!c) return;
    DL(DL_VERTEX, 4, DF(x), DF(y), DF(z), DF(w));
    if (!c->in_begin) return;
    if (c->imm_n >= c->imm_cap) {
        int had = c->imm_cap;
        imm_grow(c, c->imm_n + 1);
        (void)had;
        for (int i = 1; i < PGL_ATTR_VERTEXID; i++) if ((c->imm_active & (1u << i)) && !c->imm[i]) c->imm[i] = malloc(sizeof(float[4]) * (size_t)c->imm_cap);
    }
    float *p = c->imm[0][c->imm_n];
    p[0] = x; p[1] = y; p[2] = z; p[3] = w;
    u32 act = c->imm_active & ~1u;
    while (act) { int s = __builtin_ctz(act); act &= act - 1; memcpy(c->imm[s][c->imm_n], c->a.cur[s], 16); }
    c->imm_n++;
}

static void imm_draw(gl_context *c, int count)
{
    const float (*streams[PGL_ATTR_COUNT])[4];
    memset(streams, 0, sizeof streams);
    streams[0] = (const float (*)[4])c->imm[0];
    for (int i = 1; i < PGL_ATTR_VERTEXID; i++) if (c->imm_active & (1u << i)) streams[i] = (const float (*)[4])c->imm[i];
    draw_common(c->imm_mode, count, NULL, count, streams, 0, 0);
}

PGLAPI void glBegin(GLenum mode)
{
    CTX_OR_RETURN(); DL(DL_BEGIN, 1, DI(mode));
    if (C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    if (mode > GL_POLYGON) { pgl_error(GL_INVALID_ENUM); return; }
    C->in_begin = 1; C->imm_mode = mode; C->imm_n = 0; C->imm_active = 1;
    if (!C->imm_cap) imm_grow(C, 256);
}
PGLAPI void glEnd(void)
{
    CTX_OR_RETURN(); DL(DL_END, 0, DI(0));
    if (!C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    C->in_begin = 0;
    if (C->imm_n) imm_draw(C, C->imm_n);
    C->imm_n = 0;
}

/* a state change inside glBegin/glEnd (glMaterial): draw the complete primitives so far, keep the vertices the rest needs */
void pgl_imm_flush_for_state(void)
{
    gl_context *c = C;
    if (!c->in_begin || !c->imm_n) return;
    int n = c->imm_n, done = 0, keep_first = 0;
    switch (c->imm_mode) {
    case GL_POINTS: done = n; break;
    case GL_LINES: done = n & ~1; break;
    case GL_TRIANGLES: done = n - n % 3; break;
    case GL_QUADS: done = n & ~3; break;
    case GL_LINE_STRIP: done = n >= 2 ? n - 1 : 0; break;
    case GL_TRIANGLE_STRIP: case GL_QUAD_STRIP: done = n >= 4 ? ((n - 2) & ~1) : 0; break;
    case GL_TRIANGLE_FAN: case GL_POLYGON: done = n >= 3 ? n - 1 : 0; keep_first = 1; break;
    default: return;
    }
    if (done <= 0) return;
    int draw_n = (c->imm_mode == GL_LINE_STRIP) ? n : (c->imm_mode == GL_TRIANGLE_STRIP || c->imm_mode == GL_QUAD_STRIP) ? done + 2 : (keep_first ? n : done);
    imm_draw(c, draw_n);
    /* move the tail down */
    int tail0 = keep_first ? n - 1 : done, ntail = n - tail0, dst = keep_first ? 1 : 0;
    for (int i = 0; i < PGL_ATTR_VERTEXID; i++) {
        if (!(c->imm_active & (1u << i)) || !c->imm[i]) continue;
        memmove(c->imm[i][dst], c->imm[i][tail0], sizeof(float[4]) * (size_t)ntail);
    }
    c->imm_n = dst + ntail;
}

/* glVertex */
PGLAPI void glVertex2f(GLfloat x, GLfloat y) { vertex(x, y, 0, 1); }
PGLAPI void glVertex3f(GLfloat x, GLfloat y, GLfloat z) { vertex(x, y, z, 1); }
PGLAPI void glVertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { vertex(x, y, z, w); }
PGLAPI void glVertex2d(GLdouble x, GLdouble y) { vertex((float)x, (float)y, 0, 1); }
PGLAPI void glVertex3d(GLdouble x, GLdouble y, GLdouble z) { vertex((float)x, (float)y, (float)z, 1); }
PGLAPI void glVertex4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w) { vertex((float)x, (float)y, (float)z, (float)w); }
PGLAPI void glVertex2i(GLint x, GLint y) { vertex((float)x, (float)y, 0, 1); }
PGLAPI void glVertex3i(GLint x, GLint y, GLint z) { vertex((float)x, (float)y, (float)z, 1); }
PGLAPI void glVertex4i(GLint x, GLint y, GLint z, GLint w) { vertex((float)x, (float)y, (float)z, (float)w); }
PGLAPI void glVertex2s(GLshort x, GLshort y) { vertex(x, y, 0, 1); }
PGLAPI void glVertex3s(GLshort x, GLshort y, GLshort z) { vertex(x, y, z, 1); }
PGLAPI void glVertex4s(GLshort x, GLshort y, GLshort z, GLshort w) { vertex(x, y, z, w); }
PGLAPI void glVertex2fv(const GLfloat *v) { vertex(v[0], v[1], 0, 1); }
PGLAPI void glVertex3fv(const GLfloat *v) { vertex(v[0], v[1], v[2], 1); }
PGLAPI void glVertex4fv(const GLfloat *v) { vertex(v[0], v[1], v[2], v[3]); }
PGLAPI void glVertex2dv(const GLdouble *v) { vertex((float)v[0], (float)v[1], 0, 1); }
PGLAPI void glVertex3dv(const GLdouble *v) { vertex((float)v[0], (float)v[1], (float)v[2], 1); }
PGLAPI void glVertex4dv(const GLdouble *v) { vertex((float)v[0], (float)v[1], (float)v[2], (float)v[3]); }
PGLAPI void glVertex2iv(const GLint *v) { vertex((float)v[0], (float)v[1], 0, 1); }
PGLAPI void glVertex3iv(const GLint *v) { vertex((float)v[0], (float)v[1], (float)v[2], 1); }
PGLAPI void glVertex4iv(const GLint *v) { vertex((float)v[0], (float)v[1], (float)v[2], (float)v[3]); }
PGLAPI void glVertex2sv(const GLshort *v) { vertex(v[0], v[1], 0, 1); }
PGLAPI void glVertex3sv(const GLshort *v) { vertex(v[0], v[1], v[2], 1); }
PGLAPI void glVertex4sv(const GLshort *v) { vertex(v[0], v[1], v[2], v[3]); }

/* glColor */
#define COL(r, g, b, a) set_attr(PGL_ATTR_COLOR, r, g, b, a)
#define UB(x) ((float)(x) * (1.0f / 255.0f))
#define SB(x) (((float)(x) * 2.0f + 1.0f) * (1.0f / 255.0f))
#define US(x) ((float)(x) * (1.0f / 65535.0f))
#define SS(x) (((float)(x) * 2.0f + 1.0f) * (1.0f / 65535.0f))
#define UI(x) ((float)((double)(x) * (1.0 / 4294967295.0)))
#define SI(x) ((float)(((double)(x) * 2.0 + 1.0) * (1.0 / 4294967295.0)))
PGLAPI void glColor3f(GLfloat r, GLfloat g, GLfloat b) { COL(r, g, b, 1); }
PGLAPI void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { COL(r, g, b, a); }
PGLAPI void glColor3d(GLdouble r, GLdouble g, GLdouble b) { COL((float)r, (float)g, (float)b, 1); }
PGLAPI void glColor4d(GLdouble r, GLdouble g, GLdouble b, GLdouble a) { COL((float)r, (float)g, (float)b, (float)a); }
PGLAPI void glColor3ub(GLubyte r, GLubyte g, GLubyte b) { COL(UB(r), UB(g), UB(b), 1); }
PGLAPI void glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) { COL(UB(r), UB(g), UB(b), UB(a)); }
PGLAPI void glColor3b(GLbyte r, GLbyte g, GLbyte b) { COL(SB(r), SB(g), SB(b), 1); }
PGLAPI void glColor4b(GLbyte r, GLbyte g, GLbyte b, GLbyte a) { COL(SB(r), SB(g), SB(b), SB(a)); }
PGLAPI void glColor3us(GLushort r, GLushort g, GLushort b) { COL(US(r), US(g), US(b), 1); }
PGLAPI void glColor4us(GLushort r, GLushort g, GLushort b, GLushort a) { COL(US(r), US(g), US(b), US(a)); }
PGLAPI void glColor3s(GLshort r, GLshort g, GLshort b) { COL(SS(r), SS(g), SS(b), 1); }
PGLAPI void glColor4s(GLshort r, GLshort g, GLshort b, GLshort a) { COL(SS(r), SS(g), SS(b), SS(a)); }
PGLAPI void glColor3ui(GLuint r, GLuint g, GLuint b) { COL(UI(r), UI(g), UI(b), 1); }
PGLAPI void glColor4ui(GLuint r, GLuint g, GLuint b, GLuint a) { COL(UI(r), UI(g), UI(b), UI(a)); }
PGLAPI void glColor3i(GLint r, GLint g, GLint b) { COL(SI(r), SI(g), SI(b), 1); }
PGLAPI void glColor4i(GLint r, GLint g, GLint b, GLint a) { COL(SI(r), SI(g), SI(b), SI(a)); }
PGLAPI void glColor3fv(const GLfloat *v) { COL(v[0], v[1], v[2], 1); }
PGLAPI void glColor4fv(const GLfloat *v) { COL(v[0], v[1], v[2], v[3]); }
PGLAPI void glColor3dv(const GLdouble *v) { COL((float)v[0], (float)v[1], (float)v[2], 1); }
PGLAPI void glColor4dv(const GLdouble *v) { COL((float)v[0], (float)v[1], (float)v[2], (float)v[3]); }
PGLAPI void glColor3ubv(const GLubyte *v) { COL(UB(v[0]), UB(v[1]), UB(v[2]), 1); }
PGLAPI void glColor4ubv(const GLubyte *v) { COL(UB(v[0]), UB(v[1]), UB(v[2]), UB(v[3])); }
PGLAPI void glColor3bv(const GLbyte *v) { COL(SB(v[0]), SB(v[1]), SB(v[2]), 1); }
PGLAPI void glColor4bv(const GLbyte *v) { COL(SB(v[0]), SB(v[1]), SB(v[2]), SB(v[3])); }
PGLAPI void glColor3usv(const GLushort *v) { COL(US(v[0]), US(v[1]), US(v[2]), 1); }
PGLAPI void glColor4usv(const GLushort *v) { COL(US(v[0]), US(v[1]), US(v[2]), US(v[3])); }
PGLAPI void glColor3sv(const GLshort *v) { COL(SS(v[0]), SS(v[1]), SS(v[2]), 1); }
PGLAPI void glColor4sv(const GLshort *v) { COL(SS(v[0]), SS(v[1]), SS(v[2]), SS(v[3])); }
PGLAPI void glColor3uiv(const GLuint *v) { COL(UI(v[0]), UI(v[1]), UI(v[2]), 1); }
PGLAPI void glColor4uiv(const GLuint *v) { COL(UI(v[0]), UI(v[1]), UI(v[2]), UI(v[3])); }
PGLAPI void glColor3iv(const GLint *v) { COL(SI(v[0]), SI(v[1]), SI(v[2]), 1); }
PGLAPI void glColor4iv(const GLint *v) { COL(SI(v[0]), SI(v[1]), SI(v[2]), SI(v[3])); }
PGLAPI void glSecondaryColor3f(GLfloat r, GLfloat g, GLfloat b) { set_attr(PGL_ATTR_COLOR2, r, g, b, 1); }
PGLAPI void glSecondaryColor3fv(const GLfloat *v) { set_attr(PGL_ATTR_COLOR2, v[0], v[1], v[2], 1); }
PGLAPI void glSecondaryColor3ub(GLubyte r, GLubyte g, GLubyte b) { set_attr(PGL_ATTR_COLOR2, UB(r), UB(g), UB(b), 1); }
PGLAPI void glSecondaryColor3ubv(const GLubyte *v) { set_attr(PGL_ATTR_COLOR2, UB(v[0]), UB(v[1]), UB(v[2]), 1); }
PGLAPI void glFogCoordf(GLfloat f) { set_attr(PGL_ATTR_FOG, f, 0, 0, 1); }
PGLAPI void glFogCoordfv(const GLfloat *f) { set_attr(PGL_ATTR_FOG, f[0], 0, 0, 1); }
PGLAPI void glFogCoordd(GLdouble f) { set_attr(PGL_ATTR_FOG, (float)f, 0, 0, 1); }

/* glNormal */
#define NRM(x, y, z) set_attr(PGL_ATTR_NORMAL, x, y, z, 1)
PGLAPI void glNormal3f(GLfloat x, GLfloat y, GLfloat z) { NRM(x, y, z); }
PGLAPI void glNormal3d(GLdouble x, GLdouble y, GLdouble z) { NRM((float)x, (float)y, (float)z); }
PGLAPI void glNormal3i(GLint x, GLint y, GLint z) { NRM(SI(x), SI(y), SI(z)); }
PGLAPI void glNormal3s(GLshort x, GLshort y, GLshort z) { NRM(SS(x), SS(y), SS(z)); }
PGLAPI void glNormal3b(GLbyte x, GLbyte y, GLbyte z) { NRM(SB(x), SB(y), SB(z)); }
PGLAPI void glNormal3fv(const GLfloat *v) { NRM(v[0], v[1], v[2]); }
PGLAPI void glNormal3dv(const GLdouble *v) { NRM((float)v[0], (float)v[1], (float)v[2]); }
PGLAPI void glNormal3iv(const GLint *v) { NRM(SI(v[0]), SI(v[1]), SI(v[2])); }
PGLAPI void glNormal3sv(const GLshort *v) { NRM(SS(v[0]), SS(v[1]), SS(v[2])); }
PGLAPI void glNormal3bv(const GLbyte *v) { NRM(SB(v[0]), SB(v[1]), SB(v[2])); }

/* glTexCoord / glMultiTexCoord */
static void texcoord(GLenum unit, float s, float t, float r, float q)
{
    unsigned u = unit >= GL_TEXTURE0 ? unit - GL_TEXTURE0 : unit;
    if (u < MAX_TEX_UNITS) set_attr(PGL_ATTR_TEX0 + (int)u, s, t, r, q);
}
PGLAPI void glTexCoord1f(GLfloat s) { texcoord(0, s, 0, 0, 1); }
PGLAPI void glTexCoord2f(GLfloat s, GLfloat t) { texcoord(0, s, t, 0, 1); }
PGLAPI void glTexCoord3f(GLfloat s, GLfloat t, GLfloat r) { texcoord(0, s, t, r, 1); }
PGLAPI void glTexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q) { texcoord(0, s, t, r, q); }
PGLAPI void glTexCoord1d(GLdouble s) { texcoord(0, (float)s, 0, 0, 1); }
PGLAPI void glTexCoord2d(GLdouble s, GLdouble t) { texcoord(0, (float)s, (float)t, 0, 1); }
PGLAPI void glTexCoord3d(GLdouble s, GLdouble t, GLdouble r) { texcoord(0, (float)s, (float)t, (float)r, 1); }
PGLAPI void glTexCoord4d(GLdouble s, GLdouble t, GLdouble r, GLdouble q) { texcoord(0, (float)s, (float)t, (float)r, (float)q); }
PGLAPI void glTexCoord1i(GLint s) { texcoord(0, (float)s, 0, 0, 1); }
PGLAPI void glTexCoord2i(GLint s, GLint t) { texcoord(0, (float)s, (float)t, 0, 1); }
PGLAPI void glTexCoord2s(GLshort s, GLshort t) { texcoord(0, s, t, 0, 1); }
PGLAPI void glTexCoord1fv(const GLfloat *v) { texcoord(0, v[0], 0, 0, 1); }
PGLAPI void glTexCoord2fv(const GLfloat *v) { texcoord(0, v[0], v[1], 0, 1); }
PGLAPI void glTexCoord3fv(const GLfloat *v) { texcoord(0, v[0], v[1], v[2], 1); }
PGLAPI void glTexCoord4fv(const GLfloat *v) { texcoord(0, v[0], v[1], v[2], v[3]); }
PGLAPI void glTexCoord2dv(const GLdouble *v) { texcoord(0, (float)v[0], (float)v[1], 0, 1); }
PGLAPI void glTexCoord3dv(const GLdouble *v) { texcoord(0, (float)v[0], (float)v[1], (float)v[2], 1); }
PGLAPI void glTexCoord2iv(const GLint *v) { texcoord(0, (float)v[0], (float)v[1], 0, 1); }
PGLAPI void glMultiTexCoord1f(GLenum u, GLfloat s) { texcoord(u, s, 0, 0, 1); }
PGLAPI void glMultiTexCoord2f(GLenum u, GLfloat s, GLfloat t) { texcoord(u, s, t, 0, 1); }
PGLAPI void glMultiTexCoord3f(GLenum u, GLfloat s, GLfloat t, GLfloat r) { texcoord(u, s, t, r, 1); }
PGLAPI void glMultiTexCoord4f(GLenum u, GLfloat s, GLfloat t, GLfloat r, GLfloat q) { texcoord(u, s, t, r, q); }
PGLAPI void glMultiTexCoord2d(GLenum u, GLdouble s, GLdouble t) { texcoord(u, (float)s, (float)t, 0, 1); }
PGLAPI void glMultiTexCoord2i(GLenum u, GLint s, GLint t) { texcoord(u, (float)s, (float)t, 0, 1); }
PGLAPI void glMultiTexCoord1fv(GLenum u, const GLfloat *v) { texcoord(u, v[0], 0, 0, 1); }
PGLAPI void glMultiTexCoord2fv(GLenum u, const GLfloat *v) { texcoord(u, v[0], v[1], 0, 1); }
PGLAPI void glMultiTexCoord3fv(GLenum u, const GLfloat *v) { texcoord(u, v[0], v[1], v[2], 1); }
PGLAPI void glMultiTexCoord4fv(GLenum u, const GLfloat *v) { texcoord(u, v[0], v[1], v[2], v[3]); }
PGLAPI void glMultiTexCoord2dv(GLenum u, const GLdouble *v) { texcoord(u, (float)v[0], (float)v[1], 0, 1); }

/* generic attributes */
static void vattr(GLuint i, float x, float y, float z, float w)
{
    if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; }
    if (i == 0) { if (C && C->in_begin) vertex(x, y, z, w); else if (C) { C->a.cur[0][0] = x; C->a.cur[0][1] = y; C->a.cur[0][2] = z; C->a.cur[0][3] = w; } }
    else set_attr((int)i, x, y, z, w);
}
PGLAPI void glVertexAttrib1f(GLuint i, GLfloat x) { vattr(i, x, 0, 0, 1); }
PGLAPI void glVertexAttrib2f(GLuint i, GLfloat x, GLfloat y) { vattr(i, x, y, 0, 1); }
PGLAPI void glVertexAttrib3f(GLuint i, GLfloat x, GLfloat y, GLfloat z) { vattr(i, x, y, z, 1); }
PGLAPI void glVertexAttrib4f(GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { vattr(i, x, y, z, w); }
PGLAPI void glVertexAttrib1fv(GLuint i, const GLfloat *v) { vattr(i, v[0], 0, 0, 1); }
PGLAPI void glVertexAttrib2fv(GLuint i, const GLfloat *v) { vattr(i, v[0], v[1], 0, 1); }
PGLAPI void glVertexAttrib3fv(GLuint i, const GLfloat *v) { vattr(i, v[0], v[1], v[2], 1); }
PGLAPI void glVertexAttrib4fv(GLuint i, const GLfloat *v) { vattr(i, v[0], v[1], v[2], v[3]); }
PGLAPI void glVertexAttrib1d(GLuint i, GLdouble x) { vattr(i, (float)x, 0, 0, 1); }
PGLAPI void glVertexAttrib2d(GLuint i, GLdouble x, GLdouble y) { vattr(i, (float)x, (float)y, 0, 1); }
PGLAPI void glVertexAttrib3d(GLuint i, GLdouble x, GLdouble y, GLdouble z) { vattr(i, (float)x, (float)y, (float)z, 1); }
PGLAPI void glVertexAttrib4d(GLuint i, GLdouble x, GLdouble y, GLdouble z, GLdouble w) { vattr(i, (float)x, (float)y, (float)z, (float)w); }
PGLAPI void glVertexAttrib4Nub(GLuint i, GLubyte x, GLubyte y, GLubyte z, GLubyte w) { vattr(i, UB(x), UB(y), UB(z), UB(w)); }
PGLAPI void glVertexAttrib4Nubv(GLuint i, const GLubyte *v) { vattr(i, UB(v[0]), UB(v[1]), UB(v[2]), UB(v[3])); }
PGLAPI void glVertexAttribI1i(GLuint i, GLint x) { vattr(i, (float)x, 0, 0, 1); }
PGLAPI void glVertexAttribI4i(GLuint i, GLint x, GLint y, GLint z, GLint w) { vattr(i, (float)x, (float)y, (float)z, (float)w); }

PGLAPI void glRectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2)
{
    glBegin(GL_QUADS); vertex(x1, y1, 0, 1); vertex(x2, y1, 0, 1); vertex(x2, y2, 0, 1); vertex(x1, y2, 0, 1); glEnd();
}
PGLAPI void glRectd(GLdouble x1, GLdouble y1, GLdouble x2, GLdouble y2) { glRectf((float)x1, (float)y1, (float)x2, (float)y2); }
PGLAPI void glRecti(GLint x1, GLint y1, GLint x2, GLint y2) { glRectf((float)x1, (float)y1, (float)x2, (float)y2); }
PGLAPI void glRects(GLshort x1, GLshort y1, GLshort x2, GLshort y2) { glRectf(x1, y1, x2, y2); }
PGLAPI void glRectfv(const GLfloat *a, const GLfloat *b) { glRectf(a[0], a[1], b[0], b[1]); }

/* display-list replay entry points */
void pgl_dl_vertex(float x, float y, float z, float w) { vertex(x, y, z, w); }
void pgl_dl_attr(int slot, float x, float y, float z, float w) { set_attr(slot, x, y, z, w); }

/* ==== buffer objects ===================================================== */
static gl_buffer **buf_binding(GLenum target)
{
    switch (target) {
    case GL_ARRAY_BUFFER: return &C->array_buf;
    case GL_ELEMENT_ARRAY_BUFFER: return &C->vao->elem;
    case GL_PIXEL_PACK_BUFFER: return &C->pixel_pack_buf;
    case GL_PIXEL_UNPACK_BUFFER: return &C->pixel_unpack_buf;
    case GL_UNIFORM_BUFFER: return &C->uniform_buf;
    case GL_COPY_READ_BUFFER: return &C->copy_read_buf;
    case GL_COPY_WRITE_BUFFER: return &C->copy_write_buf;
    }
    return NULL;
}
gl_buffer *pgl_buffer_for_target(GLenum target, int *ok)
{
    gl_buffer **b = buf_binding(target);
    if (!b) { pgl_error(GL_INVALID_ENUM); *ok = 0; return NULL; }
    if (!*b) { pgl_error(GL_INVALID_OPERATION); *ok = 0; return NULL; }
    *ok = 1;
    return *b;
}
PGLAPI void glGenBuffers(GLsizei n, GLuint *ids) { CTX_OR_RETURN(); if (n <= 0) return; GLuint s = nt_alloc(&C->sh->buffers, n); for (int i = 0; i < n; i++) ids[i] = s + (GLuint)i; }
PGLAPI void glBindBuffer(GLenum target, GLuint name)
{
    CTX_OR_RETURN();
    gl_buffer **b = buf_binding(target);
    if (!b) { pgl_error(GL_INVALID_ENUM); return; }
    if (!name) { *b = NULL; return; }
    gl_buffer *o = nt_get(&C->sh->buffers, name);
    if (!nt_live(o)) { o = pgl_zalloc(sizeof *o); o->name = name; o->usage = GL_STATIC_DRAW; nt_set(&C->sh->buffers, name, o); }
    *b = o;
}
PGLAPI void glBindBufferBase(GLenum target, GLuint index, GLuint name) { (void)index; glBindBuffer(target, name); }
PGLAPI void glBindBufferRange(GLenum target, GLuint index, GLuint name, GLintptr off, GLsizeiptr size) { (void)index; (void)off; (void)size; glBindBuffer(target, name); }
PGLAPI void glDeleteBuffers(GLsizei n, const GLuint *ids)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        gl_buffer *o = nt_get(&C->sh->buffers, ids[i]);
        if (!ids[i] || !o) continue;
        nt_set(&C->sh->buffers, ids[i], NULL);
        if (o == NT_RESERVED) continue;
        if (C->array_buf == o) C->array_buf = NULL;
        if (C->vao->elem == o) C->vao->elem = NULL;
        if (C->pixel_pack_buf == o) C->pixel_pack_buf = NULL;
        if (C->pixel_unpack_buf == o) C->pixel_unpack_buf = NULL;
        if (C->uniform_buf == o) C->uniform_buf = NULL;
        for (int k = 0; k < PGL_ATTR_COUNT; k++) if (C->vao->a[k].buf == o) { C->vao->a[k].buf = NULL; C->vao->a[k].enabled = 0; }
        free(o->data); free(o);
    }
}
PGLAPI GLboolean glIsBuffer(GLuint name) { CTX_OR_RETURN(0); return nt_live(nt_get(&C->sh->buffers, name)); }
PGLAPI void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    CTX_OR_RETURN();
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return;
    if (size < 0) { pgl_error(GL_INVALID_VALUE); return; }
    u8 *nd = malloc((size_t)size + 16);
    if (!nd) { pgl_error(GL_OUT_OF_MEMORY); return; }
    if (data) memcpy(nd, data, (size_t)size); else memset(nd, 0, (size_t)size);
    free(b->data);
    b->data = nd; b->size = (size_t)size; b->usage = usage;
}
PGLAPI void glBufferSubData(GLenum target, GLintptr off, GLsizeiptr size, const void *data)
{
    CTX_OR_RETURN();
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return;
    if (off < 0 || size < 0 || (size_t)(off + size) > b->size) { pgl_error(GL_INVALID_VALUE); return; }
    memcpy(b->data + off, data, (size_t)size);
}
PGLAPI void glGetBufferSubData(GLenum target, GLintptr off, GLsizeiptr size, void *data)
{
    CTX_OR_RETURN();
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return;
    if (off < 0 || size < 0 || (size_t)(off + size) > b->size) { pgl_error(GL_INVALID_VALUE); return; }
    memcpy(data, b->data + off, (size_t)size);
}
PGLAPI void *glMapBuffer(GLenum target, GLenum access)
{
    CTX_OR_RETURN(NULL); (void)access;
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return NULL;
    b->mapped = 1;
    return b->data;
}
PGLAPI void *glMapBufferRange(GLenum target, GLintptr off, GLsizeiptr len, GLbitfield access)
{
    CTX_OR_RETURN(NULL); (void)access;
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return NULL;
    if (off < 0 || len < 0 || (size_t)(off + len) > b->size) { pgl_error(GL_INVALID_VALUE); return NULL; }
    b->mapped = 1;
    return b->data + off;
}
PGLAPI GLboolean glUnmapBuffer(GLenum target) { CTX_OR_RETURN(0); int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok); if (!ok) return 0; b->mapped = 0; return 1; }
PGLAPI void glFlushMappedBufferRange(GLenum target, GLintptr off, GLsizeiptr len) { (void)target; (void)off; (void)len; }
PGLAPI void glGetBufferParameteriv(GLenum target, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok);
    if (!ok) return;
    switch (pname) {
    case GL_BUFFER_SIZE: *v = (GLint)b->size; break;
    case GL_BUFFER_USAGE: *v = (GLint)b->usage; break;
    case GL_BUFFER_MAPPED: *v = b->mapped; break;
    case GL_BUFFER_ACCESS: *v = GL_READ_WRITE; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetBufferPointerv(GLenum target, GLenum pname, void **p) { CTX_OR_RETURN(); (void)pname; int ok; gl_buffer *b = pgl_buffer_for_target(target, &ok); *p = ok && b->mapped ? b->data : NULL; }
PGLAPI void glCopyBufferSubData(GLenum rt, GLenum wt, GLintptr ro, GLintptr wo, GLsizeiptr size)
{
    CTX_OR_RETURN();
    int ok1, ok2; gl_buffer *r = pgl_buffer_for_target(rt, &ok1), *w = pgl_buffer_for_target(wt, &ok2);
    if (!ok1 || !ok2) return;
    if (ro < 0 || wo < 0 || size < 0 || (size_t)(ro + size) > r->size || (size_t)(wo + size) > w->size) { pgl_error(GL_INVALID_VALUE); return; }
    memmove(w->data + wo, r->data + ro, (size_t)size);
}

/* ==== vertex arrays ====================================================== */
PGLAPI void glGenVertexArrays(GLsizei n, GLuint *ids) { CTX_OR_RETURN(); if (n <= 0) return; GLuint s = nt_alloc(&C->vaos, n); for (int i = 0; i < n; i++) ids[i] = s + (GLuint)i; }
PGLAPI void glBindVertexArray(GLuint name)
{
    CTX_OR_RETURN();
    if (!name) { C->vao = &C->default_vao; return; }
    gl_vao *v = nt_get(&C->vaos, name);
    if (!v) { pgl_error(GL_INVALID_OPERATION); return; }
    if (v == NT_RESERVED) {
        v = pgl_zalloc(sizeof *v); v->name = name;
        for (int i = 0; i < PGL_ATTR_COUNT; i++) { v->a[i].size = 4; v->a[i].type = GL_FLOAT; }
        nt_set(&C->vaos, name, v);
    }
    C->vao = v;
}
PGLAPI void glDeleteVertexArrays(GLsizei n, const GLuint *ids)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        gl_vao *v = nt_get(&C->vaos, ids[i]);
        if (!ids[i] || !v) continue;
        nt_set(&C->vaos, ids[i], NULL);
        if (v == NT_RESERVED) continue;
        if (C->vao == v) C->vao = &C->default_vao;
        free(v);
    }
}
PGLAPI GLboolean glIsVertexArray(GLuint name) { CTX_OR_RETURN(0); return nt_live(nt_get(&C->vaos, name)); }

static void set_array(int slot, int size, GLenum type, int normalized, int integer, int stride, const void *ptr)
{
    gl_array *a = &C->vao->a[slot];
    a->size = (u8)size; a->type = type; a->normalized = (u8)normalized; a->integer = (u8)integer; a->stride = stride; a->ptr = ptr; a->buf = C->array_buf;
}
PGLAPI void glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr)
{
    CTX_OR_RETURN();
    if (i >= PGL_MAX_ATTRIBS || size < 1 || (size > 4 && size != GL_BGRA) || stride < 0) { pgl_error(GL_INVALID_VALUE); return; }
    set_array((int)i, size == GL_BGRA ? 4 : size, type, norm, 0, stride, ptr);
}
PGLAPI void glVertexAttribIPointer(GLuint i, GLint size, GLenum type, GLsizei stride, const void *ptr)
{
    CTX_OR_RETURN();
    if (i >= PGL_MAX_ATTRIBS || size < 1 || size > 4 || stride < 0) { pgl_error(GL_INVALID_VALUE); return; }
    set_array((int)i, size, type, 0, 1, stride, ptr);
}
PGLAPI void glEnableVertexAttribArray(GLuint i) { CTX_OR_RETURN(); if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; } C->vao->a[i].enabled = 1; }
PGLAPI void glDisableVertexAttribArray(GLuint i) { CTX_OR_RETURN(); if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; } C->vao->a[i].enabled = 0; }
PGLAPI void glVertexAttribDivisor(GLuint i, GLuint d) { CTX_OR_RETURN(); if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; } C->vao->a[i].divisor = d; }
PGLAPI void glGetVertexAttribiv(GLuint i, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; }
    gl_array *a = &C->vao->a[i];
    switch (pname) {
    case GL_VERTEX_ATTRIB_ARRAY_ENABLED: *v = a->enabled; break;
    case GL_VERTEX_ATTRIB_ARRAY_SIZE: *v = a->size; break;
    case GL_VERTEX_ATTRIB_ARRAY_STRIDE: *v = a->stride; break;
    case GL_VERTEX_ATTRIB_ARRAY_TYPE: *v = (GLint)a->type; break;
    case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: *v = a->normalized; break;
    case GL_VERTEX_ATTRIB_ARRAY_INTEGER: *v = a->integer; break;
    case GL_VERTEX_ATTRIB_ARRAY_DIVISOR: *v = (GLint)a->divisor; break;
    case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: *v = a->buf ? (GLint)a->buf->name : 0; break;
    case GL_CURRENT_VERTEX_ATTRIB: for (int k = 0; k < 4; k++) v[k] = (GLint)C->a.cur[i][k]; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetVertexAttribfv(GLuint i, GLenum pname, GLfloat *v)
{
    CTX_OR_RETURN();
    if (i >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; }
    if (pname == GL_CURRENT_VERTEX_ATTRIB) { memcpy(v, C->a.cur[i], 16); return; }
    GLint t = 0; glGetVertexAttribiv(i, pname, &t); *v = (float)t;
}
PGLAPI void glGetVertexAttribPointerv(GLuint i, GLenum pname, void **p) { CTX_OR_RETURN(); (void)pname; *p = i < PGL_MAX_ATTRIBS ? (void *)C->vao->a[i].ptr : NULL; }

PGLAPI void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(0, size, type, 0, 0, stride, p); }
PGLAPI void glNormalPointer(GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(PGL_ATTR_NORMAL, 3, type, 1, 0, stride, p); }
PGLAPI void glColorPointer(GLint size, GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(PGL_ATTR_COLOR, size, type, 1, 0, stride, p); }
PGLAPI void glSecondaryColorPointer(GLint size, GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(PGL_ATTR_COLOR2, size, type, 1, 0, stride, p); }
PGLAPI void glFogCoordPointer(GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(PGL_ATTR_FOG, 1, type, 0, 0, stride, p); }
PGLAPI void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *p) { CTX_OR_RETURN(); set_array(PGL_ATTR_TEX0 + C->client_unit, size, type, 0, 0, stride, p); }
PGLAPI void glEdgeFlagPointer(GLsizei stride, const void *p) { (void)stride; (void)p; }
PGLAPI void glIndexPointer(GLenum type, GLsizei stride, const void *p) { (void)type; (void)stride; (void)p; }
PGLAPI void glClientActiveTexture(GLenum t) { CTX_OR_RETURN(); if (t - GL_TEXTURE0 < MAX_TEX_UNITS) C->client_unit = (int)(t - GL_TEXTURE0); else pgl_error(GL_INVALID_ENUM); }
static int client_slot(GLenum cap)
{
    switch (cap) {
    case GL_VERTEX_ARRAY: return 0;
    case GL_NORMAL_ARRAY: return PGL_ATTR_NORMAL;
    case GL_COLOR_ARRAY: return PGL_ATTR_COLOR;
    case GL_SECONDARY_COLOR_ARRAY: return PGL_ATTR_COLOR2;
    case GL_FOG_COORD_ARRAY: return PGL_ATTR_FOG;
    case GL_TEXTURE_COORD_ARRAY: return PGL_ATTR_TEX0 + C->client_unit;
    }
    return -1;
}
PGLAPI void glEnableClientState(GLenum cap) { CTX_OR_RETURN(); int s = client_slot(cap); if (s >= 0) C->vao->a[s].enabled = 1; else if (cap != GL_EDGE_FLAG_ARRAY && cap != GL_INDEX_ARRAY) pgl_error(GL_INVALID_ENUM); }
PGLAPI void glDisableClientState(GLenum cap) { CTX_OR_RETURN(); int s = client_slot(cap); if (s >= 0) C->vao->a[s].enabled = 0; else if (cap != GL_EDGE_FLAG_ARRAY && cap != GL_INDEX_ARRAY) pgl_error(GL_INVALID_ENUM); }
PGLAPI void glGetPointerv(GLenum pname, void **p)
{
    CTX_OR_RETURN();
    int s = pname == GL_VERTEX_ARRAY_POINTER ? 0 : pname == GL_NORMAL_ARRAY_POINTER ? PGL_ATTR_NORMAL : pname == GL_COLOR_ARRAY_POINTER ? PGL_ATTR_COLOR :
            pname == GL_TEXTURE_COORD_ARRAY_POINTER ? PGL_ATTR_TEX0 + C->client_unit : -1;
    if (pname == GL_SELECTION_BUFFER_POINTER) { *p = C->select_buf; return; }
    *p = s >= 0 ? (void *)C->vao->a[s].ptr : NULL;
}
PGLAPI void glInterleavedArrays(GLenum format, GLsizei stride, const void *ptr)
{
    CTX_OR_RETURN();
    int tc = 0, cc = 0, nn = 0, vc = 3;
    GLenum ctype = GL_FLOAT;
    switch (format) {
    case GL_V2F: vc = 2; break;
    case GL_V3F: break;
    case GL_C4UB_V2F: cc = 4; ctype = GL_UNSIGNED_BYTE; vc = 2; break;
    case GL_C4UB_V3F: cc = 4; ctype = GL_UNSIGNED_BYTE; break;
    case GL_C3F_V3F: cc = 3; break;
    case GL_N3F_V3F: nn = 1; break;
    case GL_C4F_N3F_V3F: cc = 4; nn = 1; break;
    case GL_T2F_V3F: tc = 2; break;
    case GL_T4F_V4F: tc = 4; vc = 4; break;
    case GL_T2F_C4UB_V3F: tc = 2; cc = 4; ctype = GL_UNSIGNED_BYTE; break;
    case GL_T2F_C3F_V3F: tc = 2; cc = 3; break;
    case GL_T2F_N3F_V3F: tc = 2; nn = 1; break;
    case GL_T2F_C4F_N3F_V3F: tc = 2; cc = 4; nn = 1; break;
    case GL_T4F_C4F_N3F_V4F: tc = 4; cc = 4; nn = 1; vc = 4; break;
    default: pgl_error(GL_INVALID_ENUM); return;
    }
    int csize = ctype == GL_UNSIGNED_BYTE ? 4 : cc * 4;
    int total = tc * 4 + csize + nn * 12 + vc * 4, off = 0;
    if (!stride) stride = total;
    const u8 *p = ptr;
    gl_vao *v = C->vao;
    v->a[PGL_ATTR_TEX0 + C->client_unit].enabled = tc != 0;
    if (tc) { glTexCoordPointer(tc, GL_FLOAT, stride, p + off); off += tc * 4; }
    v->a[PGL_ATTR_COLOR].enabled = cc != 0;
    if (cc) { glColorPointer(cc, ctype, stride, p + off); off += csize; }
    v->a[PGL_ATTR_NORMAL].enabled = nn != 0;
    if (nn) { glNormalPointer(GL_FLOAT, stride, p + off); off += 12; }
    v->a[0].enabled = 1;
    glVertexPointer(vc, GL_FLOAT, stride, p + off);
}

static int type_size(GLenum t)
{
    switch (t) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: return 2;
    case GL_DOUBLE: return 8;
    default: return 4;
    }
}
static const u8 *array_base(const gl_array *a)
{
    if (a->buf) return a->buf->data ? a->buf->data + (size_t)a->ptr : NULL;
    return a->ptr;
}
static void fetch(const gl_array *a, const u8 *base, int index, float *o)
{
    int stride = a->stride ? a->stride : a->size * type_size(a->type);
    const u8 *p = base + (size_t)index * (size_t)stride;
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    int n = a->size, nm = a->normalized;
    switch (a->type) {
    case GL_FLOAT: { float f[4]; memcpy(f, p, (size_t)n * 4); for (int i = 0; i < n; i++) o[i] = f[i]; break; }
    case GL_DOUBLE: { double f[4]; memcpy(f, p, (size_t)n * 8); for (int i = 0; i < n; i++) o[i] = (float)f[i]; break; }
    case GL_UNSIGNED_BYTE: for (int i = 0; i < n; i++) o[i] = nm ? UB(p[i]) : (float)p[i]; break;
    case GL_BYTE: for (int i = 0; i < n; i++) { s8 v = (s8)p[i]; o[i] = nm ? pgl_max((float)v / 127.0f, -1.0f) : (float)v; } break;
    case GL_UNSIGNED_SHORT: { u16 v[4]; memcpy(v, p, (size_t)n * 2); for (int i = 0; i < n; i++) o[i] = nm ? US(v[i]) : (float)v[i]; break; }
    case GL_SHORT: { s16 v[4]; memcpy(v, p, (size_t)n * 2); for (int i = 0; i < n; i++) o[i] = nm ? pgl_max((float)v[i] / 32767.0f, -1.0f) : (float)v[i]; break; }
    case GL_UNSIGNED_INT: { u32 v[4]; memcpy(v, p, (size_t)n * 4); for (int i = 0; i < n; i++) o[i] = nm ? UI(v[i]) : (float)v[i]; break; }
    case GL_INT: { s32 v[4]; memcpy(v, p, (size_t)n * 4); for (int i = 0; i < n; i++) o[i] = nm ? (float)((double)v[i] / 2147483647.0) : (float)v[i]; break; }
    }
}

PGLAPI void glArrayElement(GLint i)
{
    CTX_OR_RETURN();
    gl_vao *v = C->vao;
    float f[4];
    for (int s = 1; s < PGL_ATTR_VERTEXID; s++) {
        const gl_array *a = &v->a[s];
        const u8 *base = a->enabled ? array_base(a) : NULL;
        if (!base) continue;
        fetch(a, base, i, f);
        set_attr(s, f[0], f[1], f[2], f[3]);
    }
    const gl_array *a = &v->a[0];
    const u8 *base = a->enabled ? array_base(a) : NULL;
    if (base) { fetch(a, base, i, f); vertex(f[0], f[1], f[2], f[3]); }
}

/* convert the enabled arrays the program reads, vertices [first, first + n) */
static int gather(gl_context *c, const glsl_program *gp, int first, int n, const float (**streams)[4], int instance, float inst_const[][4], u32 *inst_mask)
{
    memset(streams, 0, sizeof(*streams) * PGL_ATTR_COUNT);
    *inst_mask = 0;
    for (int k = 0; k < gp->nvs_in; k++) {
        int s = gp->vs_in[k].src;
        if (s >= PGL_ATTR_VERTEXID || streams[s] || (*inst_mask & (1u << s))) continue;
        const gl_array *a = &c->vao->a[s];
        if (!a->enabled) continue;
        const u8 *base = array_base(a);
        if (!base) continue;
        if (a->divisor) { fetch(a, base, instance / (int)a->divisor, inst_const[s]); *inst_mask |= 1u << s; continue; }
        if (c->stream_cap[s] < n) {
            c->stream_cap[s] = n + n / 2 + 64;
            free(c->stream[s]);
            c->stream[s] = malloc(sizeof(float[4]) * (size_t)c->stream_cap[s]);
        }
        float (*o)[4] = c->stream[s];
        int stride = a->stride ? a->stride : a->size * type_size(a->type);
        if (a->type == GL_FLOAT) {                 /* the common case, inlined */
            const u8 *p = base + (size_t)first * (size_t)stride;
            int sz = a->size;
            for (int i = 0; i < n; i++, p += stride) {
                float f[4] = { 0, 0, 0, 1 };
                memcpy(f, p, (size_t)sz * 4);
                o[i][0] = f[0]; o[i][1] = f[1]; o[i][2] = f[2]; o[i][3] = f[3];
            }
        } else for (int i = 0; i < n; i++) fetch(a, base, first + i, o[i]);
        streams[s] = (const float (*)[4])o;
    }
    return 1;
}

static gl_program *draw_program(gl_context *c)
{
    gl_program *prog = c->program;
    if (!prog || !prog->linked) { if (c->core_profile) return NULL; prog = pgl_ff_program(c); }
    return prog && prog->gp ? prog : NULL;
}

static void draw_arrays(GLenum mode, int first, int count, int instances)
{
    gl_context *c = C;
    if (c->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    if (count < 0 || first < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (mode > GL_POLYGON) { pgl_error(GL_INVALID_ENUM); return; }
    if (c->dl_cur) {
        glBegin(mode);
        for (int i = 0; i < count; i++) glArrayElement(first + i);
        glEnd();
        return;
    }
    if (!count || c->render_mode != GL_RENDER) return;
    gl_program *prog = draw_program(c);
    if (!prog) return;
    const float (*streams[PGL_ATTR_COUNT])[4];
    float inst_const[PGL_ATTR_COUNT][4];
    u32 im;
    for (int inst = 0; inst < instances; inst++) {
        if (inst == 0 || 1) gather(c, prog->gp, first, count, streams, inst, inst_const, &im);
        float saved[PGL_ATTR_COUNT][4];
        if (im) { memcpy(saved, c->a.cur, sizeof saved); for (int s = 0; s < PGL_ATTR_VERTEXID; s++) if (im & (1u << s)) memcpy(c->a.cur[s], inst_const[s], 16); }
        draw_common(mode, count, NULL, count, streams, inst, first);
        if (im) memcpy(c->a.cur, saved, sizeof saved);
    }
}

static void draw_elements(GLenum mode, int count, GLenum type, const void *indices, int basevertex, int instances)
{
    gl_context *c = C;
    if (c->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    if (count < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (mode > GL_POLYGON || (type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)) { pgl_error(GL_INVALID_ENUM); return; }
    const u8 *ip = indices;
    if (c->vao->elem) { if (!c->vao->elem->data) return; ip = c->vao->elem->data + (size_t)indices; }
    if (!ip || !count) return;
    if (c->idx_cap < count) { c->idx_cap = count + count / 2 + 64; free(c->idx_tmp); c->idx_tmp = malloc(sizeof(u32) * (size_t)c->idx_cap); }
    u32 *ix = c->idx_tmp, lo = 0xFFFFFFFFu, hi = 0;
    for (int i = 0; i < count; i++) {
        u32 v;
        if (type == GL_UNSIGNED_BYTE) v = ip[i];
        else if (type == GL_UNSIGNED_SHORT) { u16 t; memcpy(&t, ip + (size_t)i * 2, 2); v = t; }
        else memcpy(&v, ip + (size_t)i * 4, 4);
        ix[i] = v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (c->dl_cur) {
        glBegin(mode);
        for (int i = 0; i < count; i++) glArrayElement((int)ix[i] + basevertex);
        glEnd();
        return;
    }
    if (c->render_mode != GL_RENDER) return;
    if (hi - lo > 16u * 1024 * 1024) return;
    gl_program *prog = draw_program(c);
    if (!prog) return;
    for (int i = 0; i < count; i++) ix[i] -= lo;
    int nverts = (int)(hi - lo) + 1;
    const float (*streams[PGL_ATTR_COUNT])[4];
    float inst_const[PGL_ATTR_COUNT][4];
    u32 im;
    for (int inst = 0; inst < instances; inst++) {
        gather(c, prog->gp, (int)lo + basevertex, nverts, streams, inst, inst_const, &im);
        float saved[PGL_ATTR_COUNT][4];
        if (im) { memcpy(saved, c->a.cur, sizeof saved); for (int s = 0; s < PGL_ATTR_VERTEXID; s++) if (im & (1u << s)) memcpy(c->a.cur[s], inst_const[s], 16); }
        draw_common(mode, count, ix, nverts, streams, inst, (int)lo + basevertex);
        if (im) memcpy(c->a.cur, saved, sizeof saved);
    }
}

PGLAPI void glDrawArrays(GLenum mode, GLint first, GLsizei count) { CTX_OR_RETURN(); draw_arrays(mode, first, count, 1); }
PGLAPI void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei n) { CTX_OR_RETURN(); draw_arrays(mode, first, count, n); }
PGLAPI void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *idx) { CTX_OR_RETURN(); draw_elements(mode, count, type, idx, 0, 1); }
PGLAPI void glDrawRangeElements(GLenum mode, GLuint s, GLuint e, GLsizei count, GLenum type, const void *idx) { CTX_OR_RETURN(); (void)s; (void)e; draw_elements(mode, count, type, idx, 0, 1); }
PGLAPI void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n) { CTX_OR_RETURN(); draw_elements(mode, count, type, idx, 0, n); }
PGLAPI void glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *idx, GLint bv) { CTX_OR_RETURN(); draw_elements(mode, count, type, idx, bv, 1); }
PGLAPI void glDrawRangeElementsBaseVertex(GLenum mode, GLuint s, GLuint e, GLsizei count, GLenum type, const void *idx, GLint bv) { CTX_OR_RETURN(); (void)s; (void)e; draw_elements(mode, count, type, idx, bv, 1); }
PGLAPI void glDrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *idx, GLsizei n, GLint bv) { CTX_OR_RETURN(); draw_elements(mode, count, type, idx, bv, n); }
PGLAPI void glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei n) { CTX_OR_RETURN(); for (int i = 0; i < n; i++) draw_arrays(mode, first[i], count[i], 1); }
PGLAPI void glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type, const void *const *idx, GLsizei n) { CTX_OR_RETURN(); for (int i = 0; i < n; i++) draw_elements(mode, count[i], type, idx[i], 0, 1); }
