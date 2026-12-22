/*
 * gl_state.c - contexts, name tables, errors, enables, the per-fragment and
 * rasteriser state, clears, glPushAttrib/glPopAttrib, glGet*, strings.
 */
#include "gl_ctx.h"

#ifndef _WIN32
__thread gl_context *pgl_cur_tls;
#endif

/* ==== name tables ======================================================== */
void *nt_get(const nametab *t, GLuint name) { return name < (GLuint)t->n ? t->p[name] : NULL; }
void nt_set(nametab *t, GLuint name, void *obj)
{
    if (name >= (GLuint)t->n) {
        int nn = t->n ? t->n : 64;
        while ((GLuint)nn <= name) nn *= 2;
        t->p = realloc(t->p, sizeof(void *) * (size_t)nn);
        memset(t->p + t->n, 0, sizeof(void *) * (size_t)(nn - t->n));
        t->n = nn;
    }
    t->p[name] = obj;
}
GLuint nt_alloc(nametab *t, int count)
{
    GLuint start = 1;
    for (;;) {
        int ok = 1;
        for (int i = 0; i < count; i++) if (nt_get(t, start + (GLuint)i)) { start += (GLuint)i + 1; ok = 0; break; }
        if (ok) break;
    }
    for (int i = 0; i < count; i++) nt_set(t, start + (GLuint)i, NT_RESERVED);
    return start;
}

void pgl_error(GLenum e) { if (pgl_cur && !pgl_cur->error) pgl_cur->error = e; }
void pgl_flush_draws(void) { if (pgl_cur) pgl_cur->drv->flush(pgl_cur->drv); }

/* ==== contexts =========================================================== */
static void attribs_init(gl_attribs *a)
{
    memset(a, 0, sizeof *a);
    for (int i = 0; i < PGL_ATTR_COUNT; i++) a->cur[i][3] = 1.0f;
    a->cur[PGL_ATTR_NORMAL][2] = 1.0f;
    a->cur[PGL_ATTR_COLOR][0] = a->cur[PGL_ATTR_COLOR][1] = a->cur[PGL_ATTR_COLOR][2] = 1.0f;
    a->raster_pos[3] = 1; a->raster_valid = 1;
    a->dither = 1; a->multisample = 1;
    a->alpha_func = GL_ALWAYS;
    a->blend_src_rgb = a->blend_src_a = GL_ONE; a->blend_dst_rgb = a->blend_dst_a = GL_ZERO;
    a->blend_eq_rgb = a->blend_eq_a = GL_FUNC_ADD;
    a->logic_op_mode = GL_COPY;
    a->color_mask[0] = a->color_mask[1] = a->color_mask[2] = a->color_mask[3] = 1;
    a->clear_depth = 1.0f;
    a->depth_func = GL_LESS; a->depth_mask = 1; a->depth_far = 1.0f;
    for (int i = 0; i < 2; i++) { a->stencil[i].func = GL_ALWAYS; a->stencil[i].sfail = a->stencil[i].zfail = a->stencil[i].zpass = GL_KEEP; a->stencil[i].mask = a->stencil[i].wmask = 255; }
    a->cull_mode = GL_BACK; a->front_face = GL_CCW; a->poly_mode[0] = a->poly_mode[1] = GL_FILL; a->shade_model = GL_SMOOTH;
    a->point_size = 1; a->line_width = 1;
    for (int i = 0; i < MAX_LIGHTS; i++) {
        gl_light *l = &a->light[i];
        l->ambient[3] = 1; l->diffuse[3] = 1; l->specular[3] = 1;
        if (i == 0) for (int k = 0; k < 4; k++) l->diffuse[k] = l->specular[k] = 1;
        l->position[2] = 1; l->spot_dir[2] = -1; l->spot_cutoff = 180; l->att[0] = 1;
    }
    for (int i = 0; i < 2; i++) {
        gl_material *m = &a->mat[i];
        m->ambient[0] = m->ambient[1] = m->ambient[2] = 0.2f; m->ambient[3] = 1;
        m->diffuse[0] = m->diffuse[1] = m->diffuse[2] = 0.8f; m->diffuse[3] = 1;
        m->specular[3] = 1; m->emission[3] = 1;
    }
    a->lm_ambient[0] = a->lm_ambient[1] = a->lm_ambient[2] = 0.2f; a->lm_ambient[3] = 1;
    a->lm_color_control = GL_SINGLE_COLOR;
    a->cm_face = GL_FRONT_AND_BACK; a->cm_mode = GL_AMBIENT_AND_DIFFUSE;
    a->fog_mode = GL_EXP; a->fog_coord_src = GL_FRAGMENT_DEPTH; a->fog_density = 1; a->fog_end = 1;
    a->matrix_mode = GL_MODELVIEW;
    for (int i = 0; i < MAX_TEX_UNITS; i++) {
        gl_texunit *u = &a->unit[i];
        u->env_mode = GL_MODULATE;
        u->combine_rgb = u->combine_a = GL_MODULATE;
        u->src_rgb[0] = u->src_a[0] = GL_TEXTURE; u->src_rgb[1] = u->src_a[1] = GL_PREVIOUS; u->src_rgb[2] = u->src_a[2] = GL_CONSTANT;
        u->op_rgb[0] = u->op_rgb[1] = GL_SRC_COLOR; u->op_rgb[2] = GL_SRC_ALPHA;
        u->op_a[0] = u->op_a[1] = u->op_a[2] = GL_SRC_ALPHA;
        u->scale_rgb = u->scale_a = 1;
        for (int k = 0; k < 4; k++) u->gen_mode[k] = GL_EYE_LINEAR;
        u->obj_plane[0][0] = u->eye_plane[0][0] = 1; u->obj_plane[1][1] = u->eye_plane[1][1] = 1;
    }
    a->hint_persp = a->hint_fog = a->hint_line = a->hint_point = a->hint_poly = a->hint_mipmap = GL_DONT_CARE;
    a->pixel_zoom[0] = a->pixel_zoom[1] = 1;
    a->draw_buffer = GL_BACK; a->read_buffer = GL_BACK;
}

gl_context *pgl_context_create(pgl_driver *drv, gl_context *share, int core, int major, int minor)
{
    gl_context *c = pgl_zalloc(sizeof *c);
    c->drv = drv;
    c->core_profile = core; c->version_major = major; c->version_minor = minor;
    if (share) { c->sh = share->sh; c->sh->refs++; }
    else { c->sh = pgl_zalloc(sizeof(gl_shared)); c->sh->refs = 1; }
    attribs_init(&c->a);
    mstack_init(&c->modelview, MATRIX_DEPTH); mstack_init(&c->projection, 4);
    for (int i = 0; i < MAX_TEX_UNITS; i++) mstack_init(&c->texmat[i], 4);
    c->cur_stack = &c->modelview;
    c->pack.alignment = c->unpack.alignment = 4;
    c->vao = &c->default_vao;
    for (int i = 0; i < PGL_ATTR_COUNT; i++) { c->default_vao.a[i].size = 4; c->default_vao.a[i].type = GL_FLOAT; }
    c->render_mode = GL_RENDER;
    c->swap_interval = 1;
    return c;
}

void pgl_share(gl_context *a, gl_context *b)
{
    if (a->sh == b->sh) return;
    if (--b->sh->refs == 0) { free(b->sh->textures.p); free(b->sh->buffers.p); free(b->sh->shaders.p); free(b->sh->lists.p); free(b->sh->renderbuffers.p); free(b->sh); }
    b->sh = a->sh; a->sh->refs++;
}

void pgl_context_destroy(gl_context *c)
{
    if (!c) return;
    gl_context *prev = pgl_cur;
    pgl_set_current(c);
    c->drv->flush(c->drv);
    pgl_ff_free(c);
    if (--c->sh->refs == 0) {
        gl_shared *s = c->sh;
        c->program = NULL;
        for (int pass = 2; pass >= 1; pass--)
            for (int i = 0; i < s->shaders.n; i++) {
                gl_shader *o = s->shaders.p[i];
                if (!nt_live(o) || o->kind != pass) continue;
                if (pass == 2) pgl_program_free(c, (gl_program *)o);
                else { glsl_shader_free(o->sh); free(o->src); free(o->log); free(o); s->shaders.p[i] = NULL; }
            }
        for (int i = 0; i < s->textures.n; i++) if (nt_live(s->textures.p[i])) pgl_tex_free(c, s->textures.p[i]);
        for (int i = 0; i < s->buffers.n; i++) if (nt_live(s->buffers.p[i])) { gl_buffer *b = s->buffers.p[i]; free(b->data); free(b); }
        for (int i = 0; i < s->renderbuffers.n; i++) if (nt_live(s->renderbuffers.p[i])) { gl_renderbuffer *r = s->renderbuffers.p[i]; if (r->img) c->drv->image_destroy(c->drv, r->img); free(r); }
        for (int i = 0; i < s->lists.n; i++) if (nt_live(s->lists.p[i])) { gl_list *l = s->lists.p[i]; free(l->ops); free(l); }
        free(s->textures.p); free(s->buffers.p); free(s->shaders.p); free(s->lists.p); free(s->renderbuffers.p);
        free(s);
    }
    for (int i = 0; i < PGL_TEX_TARGETS; i++) if (c->default_tex[i]) pgl_tex_free(c, c->default_tex[i]);
    for (int i = 0; i < c->vaos.n; i++) if (nt_live(c->vaos.p[i])) free(c->vaos.p[i]);
    for (int i = 0; i < c->fbos.n; i++) if (nt_live(c->fbos.p[i])) free(c->fbos.p[i]);
    free(c->vaos.p); free(c->fbos.p);
    for (int i = 0; i < PGL_ATTR_COUNT; i++) { free(c->imm[i]); free(c->stream[i]); }
    for (int i = 0; i < c->attr_depth; i++) free(c->attr_stack[i]);
    free(c->modelview.stack); free(c->projection.stack);
    for (int i = 0; i < MAX_TEX_UNITS; i++) free(c->texmat[i].stack);
    free(c->idx_tmp); free(c->ext_string);
    pgl_set_current(prev == c ? NULL : prev);
    free(c);
}

void pgl_make_current(gl_context *c) { gl_context *o = pgl_cur; if (o && o != c) o->drv->flush(o->drv); pgl_set_current(c); }

void pgl_set_window(gl_context *c, drv_image *color, drv_image *depth, int w, int h, int dbl)
{
    c->win_color = color; c->win_depth = depth; c->win_w = w; c->win_h = h; c->win_double = dbl;
    if (!c->first_viewport_done && w > 0) {
        c->a.viewport[0] = c->a.viewport[1] = 0; c->a.viewport[2] = w; c->a.viewport[3] = h;
        c->a.scissor[0] = c->a.scissor[1] = 0; c->a.scissor[2] = w; c->a.scissor[3] = h;
        c->a.draw_buffer = c->a.read_buffer = dbl ? GL_BACK : GL_FRONT;
        c->first_viewport_done = 1;
    }
}

/* ==== errors, flush ====================================================== */
PGLAPI GLenum glGetError(void) { CTX_OR_RETURN(GL_INVALID_OPERATION); GLenum e = C->error; C->error = 0; return e; }
PGLAPI void glFlush(void) { CTX_OR_RETURN(); C->drv->flush(C->drv); if (!C->draw_fbo && C->a.draw_buffer == GL_FRONT && C->present_front) C->present_front(C); }
PGLAPI void glFinish(void) { glFlush(); }

/* ==== enable / disable =================================================== */
static u8 *cap_ptr(GLenum cap)
{
    gl_attribs *a = &C->a;
    gl_texunit *u = &a->unit[a->active_unit < MAX_TEX_UNITS ? a->active_unit : 0];
    switch (cap) {
    case GL_ALPHA_TEST: return &a->alpha_test;
    case GL_BLEND: return &a->blend;
    case GL_COLOR_MATERIAL: return &a->color_material;
    case GL_CULL_FACE: return &a->cull_face;
    case GL_DEPTH_TEST: return &a->depth_test;
    case GL_DITHER: return &a->dither;
    case GL_FOG: return &a->fog;
    case GL_LIGHTING: return &a->lighting;
    case GL_LINE_SMOOTH: return &a->line_smooth;
    case GL_LINE_STIPPLE: return &a->line_stipple;
    case GL_COLOR_LOGIC_OP: return &a->logic_op;
    case GL_NORMALIZE: return &a->normalize;
    case GL_RESCALE_NORMAL: return &a->rescale_normal;
    case GL_POINT_SMOOTH: return &a->point_smooth;
    case GL_POLYGON_SMOOTH: return &a->polygon_smooth;
    case GL_SCISSOR_TEST: return &a->scissor_test;
    case GL_STENCIL_TEST: return &a->stencil_test;
    case GL_POLYGON_OFFSET_FILL: return &a->offset_fill;
    case GL_POLYGON_OFFSET_LINE: return &a->offset_line;
    case GL_POLYGON_OFFSET_POINT: return &a->offset_point;
    case GL_MULTISAMPLE: return &a->multisample;
    case GL_POINT_SPRITE: return &a->point_sprite;
    case GL_VERTEX_PROGRAM_POINT_SIZE: return &a->program_point_size;
    case GL_VERTEX_PROGRAM_TWO_SIDE: return &a->vp_two_side;
    case GL_DEPTH_CLAMP: return &a->depth_clamp;
    case GL_COLOR_SUM: return &a->color_sum;
    case GL_TEXTURE_1D: return &u->enabled[PGL_TEX_1D];
    case GL_TEXTURE_2D: return &u->enabled[PGL_TEX_2D];
    case GL_TEXTURE_3D: return &u->enabled[PGL_TEX_3D];
    case GL_TEXTURE_CUBE_MAP: return &u->enabled[PGL_TEX_CUBE];
    case GL_TEXTURE_RECTANGLE: return &u->enabled[PGL_TEX_RECT];
    case GL_TEXTURE_GEN_S: return &u->gen[0];
    case GL_TEXTURE_GEN_T: return &u->gen[1];
    case GL_TEXTURE_GEN_R: return &u->gen[2];
    case GL_TEXTURE_GEN_Q: return &u->gen[3];
    }
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + MAX_LIGHTS) return &a->light[cap - GL_LIGHT0].enabled;
    if (cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + MAX_CLIP) return &a->clip_enabled[cap - GL_CLIP_PLANE0];
    return NULL;
}
static int ignored_cap(GLenum cap)
{
    switch (cap) {
    case GL_POLYGON_STIPPLE: case GL_AUTO_NORMAL: case GL_INDEX_LOGIC_OP: case GL_TEXTURE_CUBE_MAP_SEAMLESS: case GL_FRAMEBUFFER_SRGB:
    case GL_SAMPLE_ALPHA_TO_COVERAGE: case GL_SAMPLE_ALPHA_TO_ONE: case GL_SAMPLE_COVERAGE: case GL_PRIMITIVE_RESTART: case GL_RASTERIZER_DISCARD:
    case GL_MAP1_VERTEX_3: case GL_MAP2_VERTEX_3: case GL_DEBUG_OUTPUT: case GL_DEBUG_OUTPUT_SYNCHRONOUS:
    case GL_STENCIL_TEST_TWO_SIDE_EXT:
        return 1;
    }
    return 0;
}
static void set_cap(GLenum cap, int on)
{
    if (C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    u8 *p = cap_ptr(cap);
    if (!p) { if (!ignored_cap(cap)) pgl_error(GL_INVALID_ENUM); return; }
    *p = (u8)on;
    if (cap == GL_COLOR_MATERIAL && on) pgl_color_material_update(C);
}
PGLAPI void glEnable(GLenum cap) { CTX_OR_RETURN(); DL(DL_ENABLE, 1, DI(cap)); set_cap(cap, 1); }
PGLAPI void glDisable(GLenum cap) { CTX_OR_RETURN(); DL(DL_DISABLE, 1, DI(cap)); set_cap(cap, 0); }
PGLAPI void glEnablei(GLenum cap, GLuint i) { (void)i; glEnable(cap); }
PGLAPI void glDisablei(GLenum cap, GLuint i) { (void)i; glDisable(cap); }
PGLAPI GLboolean glIsEnabled(GLenum cap)
{
    CTX_OR_RETURN(0);
    u8 *p = cap_ptr(cap);
    if (!p) {
        gl_vao *v = C->vao;
        switch (cap) {
        case GL_VERTEX_ARRAY: return v->a[0].enabled;
        case GL_NORMAL_ARRAY: return v->a[PGL_ATTR_NORMAL].enabled;
        case GL_COLOR_ARRAY: return v->a[PGL_ATTR_COLOR].enabled;
        case GL_TEXTURE_COORD_ARRAY: return v->a[PGL_ATTR_TEX0 + C->client_unit].enabled;
        }
        if (!ignored_cap(cap)) pgl_error(GL_INVALID_ENUM);
        return 0;
    }
    return *p;
}
PGLAPI GLboolean glIsEnabledi(GLenum cap, GLuint i) { (void)i; return glIsEnabled(cap); }

/* ==== per-fragment state ================================================= */
PGLAPI void glAlphaFunc(GLenum func, GLclampf ref) { CTX_OR_RETURN(); DL(DL_ALPHAFUNC, 2, DI(func), DF(ref)); C->a.alpha_func = func; C->a.alpha_ref = pgl_clampf(ref, 0, 1); }
PGLAPI void glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da)
{
    CTX_OR_RETURN(); DL(DL_BLENDFUNC, 4, DI(sr), DI(dr), DI(sa), DI(da));
    C->a.blend_src_rgb = sr; C->a.blend_dst_rgb = dr; C->a.blend_src_a = sa; C->a.blend_dst_a = da;
}
PGLAPI void glBlendFunc(GLenum s, GLenum d) { glBlendFuncSeparate(s, d, s, d); }
PGLAPI void glBlendEquationSeparate(GLenum rgb, GLenum a) { CTX_OR_RETURN(); DL(DL_BLENDEQ, 2, DI(rgb), DI(a)); C->a.blend_eq_rgb = rgb; C->a.blend_eq_a = a; }
PGLAPI void glBlendEquation(GLenum m) { glBlendEquationSeparate(m, m); }
PGLAPI void glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    CTX_OR_RETURN(); DL(DL_BLENDCOLOR, 4, DF(r), DF(g), DF(b), DF(a));
    C->a.blend_color[0] = pgl_clampf(r, 0, 1); C->a.blend_color[1] = pgl_clampf(g, 0, 1); C->a.blend_color[2] = pgl_clampf(b, 0, 1); C->a.blend_color[3] = pgl_clampf(a, 0, 1);
}
PGLAPI void glLogicOp(GLenum op) { CTX_OR_RETURN(); DL(DL_LOGICOP, 1, DI(op)); C->a.logic_op_mode = op; }
PGLAPI void glDepthFunc(GLenum f) { CTX_OR_RETURN(); DL(DL_DEPTHFUNC, 1, DI(f)); if (f < GL_NEVER || f > GL_ALWAYS) { pgl_error(GL_INVALID_ENUM); return; } C->a.depth_func = f; }
PGLAPI void glDepthMask(GLboolean m) { CTX_OR_RETURN(); DL(DL_DEPTHMASK, 1, DI(m)); C->a.depth_mask = m != 0; }
PGLAPI void glDepthRange(GLclampd n, GLclampd f) { CTX_OR_RETURN(); DL(DL_DEPTHRANGE, 2, DF(n), DF(f)); C->a.depth_near = pgl_clampf((float)n, 0, 1); C->a.depth_far = pgl_clampf((float)f, 0, 1); }
PGLAPI void glDepthRangef(GLclampf n, GLclampf f) { glDepthRange(n, f); }
PGLAPI void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    CTX_OR_RETURN(); DL(DL_COLORMASK, 4, DI(r), DI(g), DI(b), DI(a));
    C->a.color_mask[0] = r != 0; C->a.color_mask[1] = g != 0; C->a.color_mask[2] = b != 0; C->a.color_mask[3] = a != 0;
}
PGLAPI void glColorMaski(GLuint i, GLboolean r, GLboolean g, GLboolean b, GLboolean a) { (void)i; glColorMask(r, g, b, a); }
PGLAPI void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask)
{
    CTX_OR_RETURN(); DL(DL_STENCILFUNC, 4, DI(face), DI(func), DI(ref), DI(mask));
    ref = ref < 0 ? 0 : ref > 255 ? 255 : ref;
    for (int i = 0; i < 2; i++) if (face == GL_FRONT_AND_BACK || (face == GL_FRONT) == (i == 0)) { C->a.stencil[i].func = (u16)func; C->a.stencil[i].ref = (u8)ref; C->a.stencil[i].mask = (u8)mask; }
}
PGLAPI void glStencilFunc(GLenum func, GLint ref, GLuint mask) { glStencilFuncSeparate(GL_FRONT_AND_BACK, func, ref, mask); }
PGLAPI void glStencilOpSeparate(GLenum face, GLenum sf, GLenum zf, GLenum zp)
{
    CTX_OR_RETURN(); DL(DL_STENCILOP, 4, DI(face), DI(sf), DI(zf), DI(zp));
    for (int i = 0; i < 2; i++) if (face == GL_FRONT_AND_BACK || (face == GL_FRONT) == (i == 0)) { C->a.stencil[i].sfail = (u16)sf; C->a.stencil[i].zfail = (u16)zf; C->a.stencil[i].zpass = (u16)zp; }
}
PGLAPI void glStencilOp(GLenum sf, GLenum zf, GLenum zp) { glStencilOpSeparate(GL_FRONT_AND_BACK, sf, zf, zp); }
PGLAPI void glStencilMaskSeparate(GLenum face, GLuint mask)
{
    CTX_OR_RETURN(); DL(DL_STENCILMASK, 2, DI(face), DI(mask));
    for (int i = 0; i < 2; i++) if (face == GL_FRONT_AND_BACK || (face == GL_FRONT) == (i == 0)) C->a.stencil[i].wmask = (u8)mask;
}
PGLAPI void glStencilMask(GLuint mask) { glStencilMaskSeparate(GL_FRONT_AND_BACK, mask); }

/* ==== rasteriser state =================================================== */
PGLAPI void glCullFace(GLenum m) { CTX_OR_RETURN(); DL(DL_CULLFACE, 1, DI(m)); C->a.cull_mode = m; }
PGLAPI void glFrontFace(GLenum m) { CTX_OR_RETURN(); DL(DL_FRONTFACE, 1, DI(m)); C->a.front_face = m; }
PGLAPI void glPolygonMode(GLenum face, GLenum mode)
{
    CTX_OR_RETURN(); DL(DL_POLYGONMODE, 2, DI(face), DI(mode));
    if (face != GL_BACK) C->a.poly_mode[0] = mode;
    if (face != GL_FRONT) C->a.poly_mode[1] = mode;
}
PGLAPI void glPolygonOffset(GLfloat factor, GLfloat units) { CTX_OR_RETURN(); DL(DL_POLYGONOFFSET, 2, DF(factor), DF(units)); C->a.offset_factor = factor; C->a.offset_units = units; }
PGLAPI void glLineWidth(GLfloat w) { CTX_OR_RETURN(); DL(DL_LINEWIDTH, 1, DF(w)); if (w <= 0) { pgl_error(GL_INVALID_VALUE); return; } C->a.line_width = w; }
PGLAPI void glPointSize(GLfloat s) { CTX_OR_RETURN(); DL(DL_POINTSIZE, 1, DF(s)); if (s <= 0) { pgl_error(GL_INVALID_VALUE); return; } C->a.point_size = s; }
PGLAPI void glShadeModel(GLenum m) { CTX_OR_RETURN(); DL(DL_SHADEMODEL, 1, DI(m)); C->a.shade_model = m; }
PGLAPI void glLineStipple(GLint f, GLushort p) { (void)f; (void)p; }
PGLAPI void glPolygonStipple(const GLubyte *m) { (void)m; }
PGLAPI void glHint(GLenum t, GLenum m) { (void)t; (void)m; }
PGLAPI void glPointParameterf(GLenum p, GLfloat v) { (void)p; (void)v; }
PGLAPI void glPointParameterfv(GLenum p, const GLfloat *v) { (void)p; (void)v; }
PGLAPI void glPointParameteri(GLenum p, GLint v) { (void)p; (void)v; }
PGLAPI void glPointParameteriv(GLenum p, const GLint *v) { (void)p; (void)v; }
PGLAPI void glProvokingVertex(GLenum m) { (void)m; }
PGLAPI void glSampleCoverage(GLclampf v, GLboolean inv) { (void)v; (void)inv; }
PGLAPI void glClampColor(GLenum t, GLenum c) { (void)t; (void)c; }
PGLAPI void glPrimitiveRestartIndex(GLuint i) { (void)i; }

PGLAPI void glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    CTX_OR_RETURN(); DL(DL_VIEWPORT, 4, DI(x), DI(y), DI(w), DI(h));
    if (w < 0 || h < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (C->on_viewport) C->on_viewport(C);
    C->a.viewport[0] = x; C->a.viewport[1] = y; C->a.viewport[2] = w > 16384 ? 16384 : w; C->a.viewport[3] = h > 16384 ? 16384 : h;
}
PGLAPI void glScissor(GLint x, GLint y, GLsizei w, GLsizei h)
{
    CTX_OR_RETURN(); DL(DL_SCISSOR, 4, DI(x), DI(y), DI(w), DI(h));
    if (w < 0 || h < 0) { pgl_error(GL_INVALID_VALUE); return; }
    C->a.scissor[0] = x; C->a.scissor[1] = y; C->a.scissor[2] = w; C->a.scissor[3] = h;
}

/* ==== clear ============================================================== */
PGLAPI void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
    CTX_OR_RETURN(); DL(DL_CLEARCOLOR, 4, DF(r), DF(g), DF(b), DF(a));
    C->a.clear_color[0] = r; C->a.clear_color[1] = g; C->a.clear_color[2] = b; C->a.clear_color[3] = a;
}
PGLAPI void glClearDepth(GLclampd d) { CTX_OR_RETURN(); DL(DL_CLEARDEPTH, 1, DF(d)); C->a.clear_depth = pgl_clampf((float)d, 0, 1); }
PGLAPI void glClearDepthf(GLclampf d) { glClearDepth(d); }
PGLAPI void glClearStencil(GLint s) { CTX_OR_RETURN(); DL(DL_CLEARSTENCIL, 1, DI(s)); C->a.clear_stencil = s; }
PGLAPI void glClearIndex(GLfloat c) { (void)c; }
PGLAPI void glClearAccum(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { (void)r; (void)g; (void)b; (void)a; }
PGLAPI void glClear(GLbitfield mask)
{
    CTX_OR_RETURN(); DL(DL_CLEAR, 1, DI(mask));
    if (C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    if (C->render_mode != GL_RENDER) return;
    pgl_draw_state ds;
    if (!pgl_build_state(C, &ds, NULL)) return;
    int what = ((mask & GL_COLOR_BUFFER_BIT) ? PGL_CLEAR_COLOR : 0) | ((mask & GL_DEPTH_BUFFER_BIT) ? PGL_CLEAR_DEPTH : 0) | ((mask & GL_STENCIL_BUFFER_BIT) ? PGL_CLEAR_STENCIL : 0);
    if (what) C->drv->clear(C->drv, &ds, what, C->a.clear_color, C->a.clear_depth, C->a.clear_stencil, C->a.stencil[0].wmask);
}
static void clear_buffer(GLenum buffer, GLint drawbuf, const float *color, float depth, int stencil)
{
    pgl_draw_state ds;
    if (!pgl_build_state(C, &ds, NULL)) return;
    if (buffer == GL_COLOR) {
        if (drawbuf < 0 || drawbuf >= PGL_MAX_DRAWBUFS) { pgl_error(GL_INVALID_VALUE); return; }
        drv_image *img = ds.color[drawbuf];
        memset(ds.color, 0, sizeof ds.color);
        ds.color[0] = img;
        if (img) C->drv->clear(C->drv, &ds, PGL_CLEAR_COLOR, color, 0, 0, 0);
    } else {
        int what = buffer == GL_DEPTH ? PGL_CLEAR_DEPTH : buffer == GL_STENCIL ? PGL_CLEAR_STENCIL : PGL_CLEAR_DEPTH | PGL_CLEAR_STENCIL;
        float z[4] = { 0, 0, 0, 0 };
        C->drv->clear(C->drv, &ds, what, z, depth, stencil, C->a.stencil[0].wmask);
    }
}
PGLAPI void glClearBufferfv(GLenum buffer, GLint drawbuf, const GLfloat *v) { CTX_OR_RETURN(); if (buffer == GL_COLOR) clear_buffer(buffer, drawbuf, v, 0, 0); else clear_buffer(GL_DEPTH, 0, NULL, v[0], 0); }
PGLAPI void glClearBufferiv(GLenum buffer, GLint drawbuf, const GLint *v)
{
    CTX_OR_RETURN();
    if (buffer == GL_STENCIL) clear_buffer(GL_STENCIL, 0, NULL, 0, v[0]);
    else { float f[4] = { (float)v[0], (float)v[1], (float)v[2], (float)v[3] }; clear_buffer(GL_COLOR, drawbuf, f, 0, 0); }
}
PGLAPI void glClearBufferuiv(GLenum buffer, GLint drawbuf, const GLuint *v) { CTX_OR_RETURN(); (void)buffer; float f[4] = { (float)v[0], (float)v[1], (float)v[2], (float)v[3] }; clear_buffer(GL_COLOR, drawbuf, f, 0, 0); }
PGLAPI void glClearBufferfi(GLenum buffer, GLint drawbuf, GLfloat depth, GLint stencil) { CTX_OR_RETURN(); (void)drawbuf; clear_buffer(buffer, 0, NULL, depth, stencil); }

PGLAPI void glDrawBuffer(GLenum b)
{
    CTX_OR_RETURN();
    if (C->draw_fbo) { C->draw_fbo->drawbuf[0] = b; C->draw_fbo->ndrawbuf = 1; }
    else C->a.draw_buffer = b;
}
PGLAPI void glDrawBuffers(GLsizei n, const GLenum *bufs)
{
    CTX_OR_RETURN();
    if (n < 0 || n > PGL_MAX_DRAWBUFS) { pgl_error(GL_INVALID_VALUE); return; }
    if (C->draw_fbo) { for (int i = 0; i < n; i++) C->draw_fbo->drawbuf[i] = bufs[i]; C->draw_fbo->ndrawbuf = n; }
    else if (n >= 1) C->a.draw_buffer = bufs[0];
}
PGLAPI void glReadBuffer(GLenum b) { CTX_OR_RETURN(); if (C->read_fbo) C->read_fbo->readbuf = b; else C->a.read_buffer = b; }

/* ==== attribute stack ==================================================== */
PGLAPI void glPushAttrib(GLbitfield mask)
{
    CTX_OR_RETURN(); DL(DL_PUSHATTRIB, 1, DI(mask));
    if (C->attr_depth >= 16) { pgl_error(GL_STACK_OVERFLOW); return; }
    gl_attribs *s = malloc(sizeof *s);
    *s = C->a;
    C->attr_stack[C->attr_depth] = s; C->attr_mask[C->attr_depth] = mask; C->attr_depth++;
}
#define CP(f) a->f = s->f
#define CPA(f) memcpy(a->f, s->f, sizeof a->f)
PGLAPI void glPopAttrib(void)
{
    CTX_OR_RETURN(); DL(DL_POPATTRIB, 0, DI(0));
    if (!C->attr_depth) { pgl_error(GL_STACK_UNDERFLOW); return; }
    C->attr_depth--;
    gl_attribs *s = C->attr_stack[C->attr_depth], *a = &C->a;
    GLbitfield m = C->attr_mask[C->attr_depth];
    int en = (m & GL_ENABLE_BIT) != 0;
    if (m & GL_CURRENT_BIT) { CPA(cur); CPA(raster_pos); CP(raster_valid); }
    if ((m & GL_COLOR_BUFFER_BIT) || en) { CP(alpha_test); CP(blend); CP(dither); CP(logic_op); }
    if (m & GL_COLOR_BUFFER_BIT) { CP(alpha_func); CP(alpha_ref); CP(blend_src_rgb); CP(blend_dst_rgb); CP(blend_src_a); CP(blend_dst_a); CP(blend_eq_rgb); CP(blend_eq_a);
                                   CPA(blend_color); CP(logic_op_mode); CPA(color_mask); CPA(clear_color); CP(draw_buffer); }
    if ((m & GL_DEPTH_BUFFER_BIT) || en) CP(depth_test);
    if (m & GL_DEPTH_BUFFER_BIT) { CP(depth_func); CP(depth_mask); CP(clear_depth); }
    if ((m & GL_STENCIL_BUFFER_BIT) || en) CP(stencil_test);
    if (m & GL_STENCIL_BUFFER_BIT) { CPA(stencil); CP(clear_stencil); }
    if ((m & GL_FOG_BIT) || en) CP(fog);
    if (m & GL_FOG_BIT) { CP(fog_mode); CP(fog_coord_src); CPA(fog_color); CP(fog_density); CP(fog_start); CP(fog_end); }
    if ((m & GL_LIGHTING_BIT) || en) { CP(lighting); CP(color_material); for (int i = 0; i < MAX_LIGHTS; i++) CP(light[i].enabled); }
    if (m & GL_LIGHTING_BIT) { CPA(light); CPA(mat); CPA(lm_ambient); CP(lm_local_viewer); CP(lm_two_side); CP(lm_color_control); CP(cm_face); CP(cm_mode); CP(shade_model); }
    if ((m & GL_POLYGON_BIT) || en) { CP(cull_face); CP(offset_fill); CP(offset_line); CP(offset_point); CP(polygon_smooth); }
    if (m & GL_POLYGON_BIT) { CP(cull_mode); CP(front_face); CPA(poly_mode); CP(offset_factor); CP(offset_units); }
    if ((m & GL_LINE_BIT) || en) { CP(line_smooth); CP(line_stipple); }
    if (m & GL_LINE_BIT) CP(line_width);
    if ((m & GL_POINT_BIT) || en) { CP(point_smooth); CP(point_sprite); }
    if (m & GL_POINT_BIT) CP(point_size);
    if ((m & GL_SCISSOR_BIT) || en) CP(scissor_test);
    if (m & GL_SCISSOR_BIT) CPA(scissor);
    if (m & GL_VIEWPORT_BIT) { CPA(viewport); CP(depth_near); CP(depth_far); }
    if ((m & GL_TRANSFORM_BIT) || en) { CP(normalize); CP(rescale_normal); CPA(clip_enabled); }
    if (m & GL_TRANSFORM_BIT) {
        CPA(clip_plane); CP(matrix_mode);
        C->cur_stack = a->matrix_mode == GL_PROJECTION ? &C->projection : a->matrix_mode == GL_TEXTURE ? &C->texmat[a->active_unit < MAX_TEX_UNITS ? a->active_unit : 0] : &C->modelview;
    }
    if ((m & GL_TEXTURE_BIT) || en) for (int i = 0; i < MAX_TEX_UNITS; i++) { CPA(unit[i].enabled); CPA(unit[i].gen); }
    if (m & GL_TEXTURE_BIT) { CPA(unit); CPA(bound_tex); CP(active_unit); }
    if (m & GL_HINT_BIT) { CP(hint_persp); CP(hint_fog); }
    if (m & GL_PIXEL_MODE_BIT) { CP(read_buffer); CPA(pixel_zoom); }
    if (m & GL_LIST_BIT) CP(list_base);
    if ((m & GL_MULTISAMPLE_BIT) || en) CP(multisample);
    free(s);
}
PGLAPI void glPushClientAttrib(GLbitfield mask) { (void)mask; }
PGLAPI void glPopClientAttrib(void) { }

/* ==== strings ============================================================ */
static const char *const ext_list[] = {
    "GL_ARB_multitexture", "GL_ARB_texture_env_add", "GL_ARB_texture_env_combine", "GL_EXT_texture_env_combine", "GL_ARB_texture_env_dot3",
    "GL_ARB_vertex_buffer_object", "GL_ARB_vertex_array_object", "GL_ARB_framebuffer_object", "GL_EXT_framebuffer_object", "GL_EXT_framebuffer_blit",
    "GL_ARB_shader_objects", "GL_ARB_vertex_shader", "GL_ARB_fragment_shader", "GL_ARB_shading_language_100", "GL_ARB_texture_non_power_of_two",
    "GL_EXT_bgra", "GL_SGIS_generate_mipmap", "GL_EXT_blend_func_separate", "GL_EXT_blend_equation_separate", "GL_EXT_blend_minmax",
    "GL_EXT_blend_subtract", "GL_EXT_blend_color", "GL_ARB_depth_texture", "GL_ARB_shadow", "GL_EXT_stencil_wrap", "GL_EXT_stencil_two_side",
    "GL_ARB_texture_cube_map", "GL_ARB_texture_border_clamp", "GL_ARB_texture_mirrored_repeat", "GL_SGIS_texture_edge_clamp", "GL_EXT_texture_edge_clamp",
    "GL_ARB_point_sprite", "GL_ARB_draw_buffers", "GL_ARB_draw_instanced", "GL_ARB_instanced_arrays", "GL_ARB_map_buffer_range",
    "GL_EXT_packed_depth_stencil", "GL_ARB_texture_rectangle", "GL_EXT_texture_lod_bias", "GL_SGIS_texture_lod", "GL_ARB_explicit_attrib_location",
    "GL_ARB_draw_elements_base_vertex", "GL_EXT_rescale_normal", "GL_EXT_separate_specular_color", "GL_EXT_secondary_color", "GL_EXT_fog_coord",
    "GL_ARB_window_pos", "GL_EXT_multi_draw_arrays", "GL_ARB_occlusion_query", "GL_EXT_draw_range_elements", "GL_ARB_transpose_matrix",
    "GL_EXT_texture_object", "GL_EXT_vertex_array", "GL_ARB_vertex_program_two_side_stub",
};
PGLAPI const GLubyte *glGetString(GLenum name)
{
    CTX_OR_RETURN(NULL);
    switch (name) {
    case GL_VENDOR: return (const GLubyte *)"Portals";
    case GL_RENDERER: return (const GLubyte *)C->drv->name;
    case GL_VERSION:
        if (C->version_major >= 3) return (const GLubyte *)(C->core_profile ? "3.3 (Core Profile) Portals GL 0.1" : "3.3 (Compatibility Profile) Portals GL 0.1");
        return (const GLubyte *)"2.1 Portals GL 0.1";
    case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte *)(C->version_major >= 3 ? "3.30" : "1.20");
    case GL_EXTENSIONS:
        if (C->core_profile) { pgl_error(GL_INVALID_ENUM); return NULL; }
        if (!C->ext_string) {
            size_t n = 1;
            for (size_t i = 0; i < PGL_COUNT(ext_list) - 1; i++) n += strlen(ext_list[i]) + 1;
            C->ext_string = malloc(n);
            C->ext_string[0] = 0;
            for (size_t i = 0; i < PGL_COUNT(ext_list) - 1; i++) { strcat(C->ext_string, ext_list[i]); strcat(C->ext_string, " "); }
        }
        return (const GLubyte *)C->ext_string;
    }
    pgl_error(GL_INVALID_ENUM);
    return NULL;
}
PGLAPI const GLubyte *glGetStringi(GLenum name, GLuint i)
{
    CTX_OR_RETURN(NULL);
    if (name != GL_EXTENSIONS || i >= PGL_COUNT(ext_list) - 1) { pgl_error(GL_INVALID_VALUE); return NULL; }
    return (const GLubyte *)ext_list[i];
}

/* ==== glGet ============================================================== */
/* returns the count; type: 0 int/enum, 1 float, 2 boolean */
static int get_values(GLenum pname, double *v, int *type)
{
    gl_attribs *a = &C->a;
    *type = 0;
    #define R1(x) do { v[0] = (double)(x); return 1; } while (0)
    #define RF1(x) do { *type = 1; v[0] = (double)(x); return 1; } while (0)
    #define RF4(p) do { *type = 1; for (int i_ = 0; i_ < 4; i_++) v[i_] = (double)(p)[i_]; return 4; } while (0)
    #define RB1(x) do { *type = 2; v[0] = (x) ? 1 : 0; return 1; } while (0)
    u8 *cap = cap_ptr(pname);
    if (cap) RB1(*cap);
    switch (pname) {
    case GL_MAJOR_VERSION: R1(C->version_major >= 3 ? 3 : 2);
    case GL_MINOR_VERSION: R1(C->version_major >= 3 ? 3 : 1);
    case GL_NUM_EXTENSIONS: R1(PGL_COUNT(ext_list) - 1);
    case GL_CONTEXT_PROFILE_MASK: R1(C->core_profile ? GL_CONTEXT_CORE_PROFILE_BIT : GL_CONTEXT_COMPATIBILITY_PROFILE_BIT);
    case GL_CONTEXT_FLAGS: R1(0);
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_CUBE_MAP_TEXTURE_SIZE: case GL_MAX_RECTANGLE_TEXTURE_SIZE: case GL_MAX_RENDERBUFFER_SIZE: R1(PGL_MAX_TEX_SIZE);
    case GL_MAX_3D_TEXTURE_SIZE: R1(256);
    case GL_MAX_TEXTURE_UNITS: case GL_MAX_TEXTURE_COORDS: R1(MAX_TEX_UNITS);
    case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: R1(16);
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: R1(MAX_IMAGE_UNITS);
    case GL_MAX_LIGHTS: R1(MAX_LIGHTS);
    case GL_MAX_CLIP_PLANES: R1(MAX_CLIP);
    case GL_MAX_VERTEX_ATTRIBS: R1(PGL_MAX_ATTRIBS);
    case GL_MAX_DRAW_BUFFERS: case GL_MAX_COLOR_ATTACHMENTS: R1(PGL_MAX_DRAWBUFS);
    case GL_MAX_MODELVIEW_STACK_DEPTH: R1(MATRIX_DEPTH);
    case GL_MAX_PROJECTION_STACK_DEPTH: case GL_MAX_TEXTURE_STACK_DEPTH: R1(4);
    case GL_MAX_ATTRIB_STACK_DEPTH: case GL_MAX_CLIENT_ATTRIB_STACK_DEPTH: R1(16);
    case GL_MAX_NAME_STACK_DEPTH: R1(64);
    case GL_MAX_LIST_NESTING: R1(64);
    case GL_MAX_VIEWPORT_DIMS: v[0] = v[1] = 16384; return 2;
    case GL_MAX_ELEMENTS_VERTICES: case GL_MAX_ELEMENTS_INDICES: R1(1 << 20);
    case GL_MAX_VARYING_FLOATS: R1(PGL_MAX_VARYING * 4);
    case GL_MAX_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS: R1(4096);
    case GL_MAX_TEXTURE_LOD_BIAS: RF1(14);
    case GL_MAX_SAMPLES: R1(1);
    case GL_SAMPLES: case GL_SAMPLE_BUFFERS: R1(0);
    case GL_SUBPIXEL_BITS: R1(8);
    case GL_RED_BITS: case GL_GREEN_BITS: case GL_BLUE_BITS: case GL_ALPHA_BITS: case GL_STENCIL_BITS: R1(8);
    case GL_DEPTH_BITS: R1(24);
    case GL_AUX_BUFFERS: case GL_ACCUM_RED_BITS: case GL_ACCUM_GREEN_BITS: case GL_ACCUM_BLUE_BITS: case GL_ACCUM_ALPHA_BITS: case GL_INDEX_BITS: R1(0);
    case GL_DOUBLEBUFFER: RB1(C->win_double);
    case GL_STEREO: RB1(0);
    case GL_RGBA_MODE: RB1(1);
    case GL_INDEX_MODE: RB1(0);
    case GL_ALIASED_POINT_SIZE_RANGE: case GL_SMOOTH_POINT_SIZE_RANGE: *type = 1; v[0] = 1; v[1] = 2048; return 2;
    case GL_ALIASED_LINE_WIDTH_RANGE: case GL_SMOOTH_LINE_WIDTH_RANGE: *type = 1; v[0] = 1; v[1] = 64; return 2;
    case GL_POINT_SIZE_GRANULARITY: case GL_LINE_WIDTH_GRANULARITY: RF1(1);
    case GL_VIEWPORT: for (int i = 0; i < 4; i++) v[i] = a->viewport[i]; return 4;
    case GL_SCISSOR_BOX: for (int i = 0; i < 4; i++) v[i] = a->scissor[i]; return 4;
    case GL_DEPTH_RANGE: *type = 1; v[0] = a->depth_near; v[1] = a->depth_far; return 2;
    case GL_MATRIX_MODE: R1(a->matrix_mode);
    case GL_MODELVIEW_MATRIX: *type = 1; for (int i = 0; i < 16; i++) v[i] = MTOP(&C->modelview)[i]; return 16;
    case GL_PROJECTION_MATRIX: *type = 1; for (int i = 0; i < 16; i++) v[i] = MTOP(&C->projection)[i]; return 16;
    case GL_TEXTURE_MATRIX: *type = 1; for (int i = 0; i < 16; i++) v[i] = MTOP(&C->texmat[a->active_unit < MAX_TEX_UNITS ? a->active_unit : 0])[i]; return 16;
    case GL_MODELVIEW_STACK_DEPTH: R1(C->modelview.depth + 1);
    case GL_PROJECTION_STACK_DEPTH: R1(C->projection.depth + 1);
    case GL_TEXTURE_STACK_DEPTH: R1(C->texmat[a->active_unit < MAX_TEX_UNITS ? a->active_unit : 0].depth + 1);
    case GL_ATTRIB_STACK_DEPTH: R1(C->attr_depth);
    case GL_CURRENT_COLOR: RF4(a->cur[PGL_ATTR_COLOR]);
    case GL_CURRENT_SECONDARY_COLOR: RF4(a->cur[PGL_ATTR_COLOR2]);
    case GL_CURRENT_NORMAL: *type = 1; for (int i = 0; i < 3; i++) v[i] = a->cur[PGL_ATTR_NORMAL][i]; return 3;
    case GL_CURRENT_TEXTURE_COORDS: RF4(a->cur[PGL_ATTR_TEX0 + (a->active_unit < MAX_TEX_UNITS ? a->active_unit : 0)]);
    case GL_CURRENT_RASTER_POSITION: RF4(a->raster_pos);
    case GL_CURRENT_RASTER_POSITION_VALID: RB1(a->raster_valid);
    case GL_CURRENT_FOG_COORD: RF1(a->cur[PGL_ATTR_FOG][0]);
    case GL_ALPHA_TEST_FUNC: R1(a->alpha_func);
    case GL_ALPHA_TEST_REF: RF1(a->alpha_ref);
    case GL_BLEND_SRC: case GL_BLEND_SRC_RGB: R1(a->blend_src_rgb);
    case GL_BLEND_DST: case GL_BLEND_DST_RGB: R1(a->blend_dst_rgb);
    case GL_BLEND_SRC_ALPHA: R1(a->blend_src_a);
    case GL_BLEND_DST_ALPHA: R1(a->blend_dst_a);
    case GL_BLEND_EQUATION_RGB: R1(a->blend_eq_rgb);
    case GL_BLEND_EQUATION_ALPHA: R1(a->blend_eq_a);
    case GL_BLEND_COLOR: RF4(a->blend_color);
    case GL_LOGIC_OP_MODE: R1(a->logic_op_mode);
    case GL_COLOR_WRITEMASK: *type = 2; for (int i = 0; i < 4; i++) v[i] = a->color_mask[i]; return 4;
    case GL_COLOR_CLEAR_VALUE: RF4(a->clear_color);
    case GL_DEPTH_CLEAR_VALUE: RF1(a->clear_depth);
    case GL_STENCIL_CLEAR_VALUE: R1(a->clear_stencil);
    case GL_DEPTH_FUNC: R1(a->depth_func);
    case GL_DEPTH_WRITEMASK: RB1(a->depth_mask);
    case GL_STENCIL_FUNC: R1(a->stencil[0].func);
    case GL_STENCIL_REF: R1(a->stencil[0].ref);
    case GL_STENCIL_VALUE_MASK: R1(a->stencil[0].mask);
    case GL_STENCIL_WRITEMASK: R1(a->stencil[0].wmask);
    case GL_STENCIL_FAIL: R1(a->stencil[0].sfail);
    case GL_STENCIL_PASS_DEPTH_FAIL: R1(a->stencil[0].zfail);
    case GL_STENCIL_PASS_DEPTH_PASS: R1(a->stencil[0].zpass);
    case GL_STENCIL_BACK_FUNC: R1(a->stencil[1].func);
    case GL_STENCIL_BACK_REF: R1(a->stencil[1].ref);
    case GL_STENCIL_BACK_VALUE_MASK: R1(a->stencil[1].mask);
    case GL_STENCIL_BACK_WRITEMASK: R1(a->stencil[1].wmask);
    case GL_STENCIL_BACK_FAIL: R1(a->stencil[1].sfail);
    case GL_STENCIL_BACK_PASS_DEPTH_FAIL: R1(a->stencil[1].zfail);
    case GL_STENCIL_BACK_PASS_DEPTH_PASS: R1(a->stencil[1].zpass);
    case GL_CULL_FACE_MODE: R1(a->cull_mode);
    case GL_FRONT_FACE: R1(a->front_face);
    case GL_POLYGON_MODE: v[0] = a->poly_mode[0]; v[1] = a->poly_mode[1]; return 2;
    case GL_POLYGON_OFFSET_FACTOR: RF1(a->offset_factor);
    case GL_POLYGON_OFFSET_UNITS: RF1(a->offset_units);
    case GL_SHADE_MODEL: R1(a->shade_model);
    case GL_POINT_SIZE: RF1(a->point_size);
    case GL_LINE_WIDTH: RF1(a->line_width);
    case GL_LIGHT_MODEL_AMBIENT: RF4(a->lm_ambient);
    case GL_LIGHT_MODEL_LOCAL_VIEWER: RB1(a->lm_local_viewer);
    case GL_LIGHT_MODEL_TWO_SIDE: RB1(a->lm_two_side);
    case GL_LIGHT_MODEL_COLOR_CONTROL: R1(a->lm_color_control);
    case GL_COLOR_MATERIAL_FACE: R1(a->cm_face);
    case GL_COLOR_MATERIAL_PARAMETER: R1(a->cm_mode);
    case GL_FOG_MODE: R1(a->fog_mode);
    case GL_FOG_COLOR: RF4(a->fog_color);
    case GL_FOG_DENSITY: RF1(a->fog_density);
    case GL_FOG_START: RF1(a->fog_start);
    case GL_FOG_END: RF1(a->fog_end);
    case GL_FOG_HINT: case GL_PERSPECTIVE_CORRECTION_HINT: case GL_LINE_SMOOTH_HINT: case GL_POINT_SMOOTH_HINT: case GL_POLYGON_SMOOTH_HINT:
    case GL_GENERATE_MIPMAP_HINT: case GL_TEXTURE_COMPRESSION_HINT: case GL_FRAGMENT_SHADER_DERIVATIVE_HINT: R1(GL_DONT_CARE);
    case GL_ACTIVE_TEXTURE: R1(GL_TEXTURE0 + a->active_unit);
    case GL_CLIENT_ACTIVE_TEXTURE: R1(GL_TEXTURE0 + C->client_unit);
    case GL_TEXTURE_BINDING_1D: R1(a->bound_tex[a->active_unit][PGL_TEX_1D]);
    case GL_TEXTURE_BINDING_2D: R1(a->bound_tex[a->active_unit][PGL_TEX_2D]);
    case GL_TEXTURE_BINDING_3D: R1(a->bound_tex[a->active_unit][PGL_TEX_3D]);
    case GL_TEXTURE_BINDING_CUBE_MAP: R1(a->bound_tex[a->active_unit][PGL_TEX_CUBE]);
    case GL_TEXTURE_BINDING_RECTANGLE: R1(a->bound_tex[a->active_unit][PGL_TEX_RECT]);
    case GL_ARRAY_BUFFER_BINDING: R1(C->array_buf ? C->array_buf->name : 0);
    case GL_ELEMENT_ARRAY_BUFFER_BINDING: R1(C->vao->elem ? C->vao->elem->name : 0);
    case GL_PIXEL_PACK_BUFFER_BINDING: R1(C->pixel_pack_buf ? C->pixel_pack_buf->name : 0);
    case GL_PIXEL_UNPACK_BUFFER_BINDING: R1(C->pixel_unpack_buf ? C->pixel_unpack_buf->name : 0);
    case GL_VERTEX_ARRAY_BINDING: R1(C->vao == &C->default_vao ? 0 : C->vao->name);
    case GL_DRAW_FRAMEBUFFER_BINDING: R1(C->draw_fbo ? C->draw_fbo->name : 0);
    case GL_READ_FRAMEBUFFER_BINDING: R1(C->read_fbo ? C->read_fbo->name : 0);
    case GL_RENDERBUFFER_BINDING: R1(C->rb ? C->rb->name : 0);
    case GL_CURRENT_PROGRAM: R1(C->program ? C->program->name : 0);
    case GL_DRAW_BUFFER: case GL_DRAW_BUFFER0: R1(C->draw_fbo ? C->draw_fbo->drawbuf[0] : a->draw_buffer);
    case GL_READ_BUFFER: R1(C->read_fbo ? C->read_fbo->readbuf : a->read_buffer);
    case GL_PACK_ALIGNMENT: R1(C->pack.alignment);
    case GL_UNPACK_ALIGNMENT: R1(C->unpack.alignment);
    case GL_PACK_ROW_LENGTH: R1(C->pack.row_length);
    case GL_UNPACK_ROW_LENGTH: R1(C->unpack.row_length);
    case GL_PACK_SKIP_ROWS: R1(C->pack.skip_rows);
    case GL_PACK_SKIP_PIXELS: R1(C->pack.skip_pixels);
    case GL_UNPACK_SKIP_ROWS: R1(C->unpack.skip_rows);
    case GL_UNPACK_SKIP_PIXELS: R1(C->unpack.skip_pixels);
    case GL_PACK_SWAP_BYTES: case GL_UNPACK_SWAP_BYTES: case GL_PACK_LSB_FIRST: case GL_UNPACK_LSB_FIRST: RB1(0);
    case GL_LIST_BASE: R1(a->list_base);
    case GL_LIST_INDEX: R1(C->dl_name);
    case GL_LIST_MODE: R1(C->dl_mode);
    case GL_RENDER_MODE: R1(C->render_mode);
    case GL_NUM_COMPRESSED_TEXTURE_FORMATS: R1(0);
    case GL_COMPRESSED_TEXTURE_FORMATS: return 0;
    case GL_NUM_SHADER_BINARY_FORMATS: case GL_NUM_PROGRAM_BINARY_FORMATS: R1(0);
    case GL_ZOOM_X: RF1(a->pixel_zoom[0]);
    case GL_ZOOM_Y: RF1(a->pixel_zoom[1]);
    case GL_MAX_UNIFORM_BUFFER_BINDINGS: case GL_MAX_VERTEX_UNIFORM_BLOCKS: case GL_MAX_FRAGMENT_UNIFORM_BLOCKS: R1(0);
    case GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT: RF1(1);
    case GL_VERTEX_ARRAY: RB1(C->vao->a[0].enabled);
    case GL_NORMAL_ARRAY: RB1(C->vao->a[PGL_ATTR_NORMAL].enabled);
    case GL_COLOR_ARRAY: RB1(C->vao->a[PGL_ATTR_COLOR].enabled);
    case GL_TEXTURE_COORD_ARRAY: RB1(C->vao->a[PGL_ATTR_TEX0 + C->client_unit].enabled);
    case GL_IMPLEMENTATION_COLOR_READ_FORMAT: R1(GL_BGRA);
    case GL_IMPLEMENTATION_COLOR_READ_TYPE: R1(GL_UNSIGNED_BYTE);
    }
    if (pname >= GL_DRAW_BUFFER1 && pname <= GL_DRAW_BUFFER15) R1(C->draw_fbo && (int)(pname - GL_DRAW_BUFFER0) < C->draw_fbo->ndrawbuf ? C->draw_fbo->drawbuf[pname - GL_DRAW_BUFFER0] : GL_NONE);
    if (pname >= GL_CLIP_PLANE0 && pname < GL_CLIP_PLANE0 + MAX_CLIP) RB1(a->clip_enabled[pname - GL_CLIP_PLANE0]);
    pgl_error(GL_INVALID_ENUM);
    return 0;
}
PGLAPI void glGetIntegerv(GLenum pname, GLint *out)
{
    CTX_OR_RETURN();
    double v[16]; int t, n = get_values(pname, v, &t);
    for (int i = 0; i < n; i++) {
        if (t == 1 && (pname == GL_CURRENT_COLOR || pname == GL_COLOR_CLEAR_VALUE || pname == GL_DEPTH_CLEAR_VALUE || pname == GL_DEPTH_RANGE || pname == GL_BLEND_COLOR || pname == GL_FOG_COLOR))
            out[i] = (GLint)(v[i] * 2147483647.0);
        else out[i] = (GLint)(t == 1 ? (v[i] < 0 ? v[i] - 0.5 : v[i] + 0.5) : v[i]);
    }
}
PGLAPI void glGetFloatv(GLenum pname, GLfloat *out) { CTX_OR_RETURN(); double v[16]; int t, n = get_values(pname, v, &t); for (int i = 0; i < n; i++) out[i] = (GLfloat)v[i]; }
PGLAPI void glGetDoublev(GLenum pname, GLdouble *out) { CTX_OR_RETURN(); double v[16]; int t, n = get_values(pname, v, &t); for (int i = 0; i < n; i++) out[i] = v[i]; }
PGLAPI void glGetBooleanv(GLenum pname, GLboolean *out) { CTX_OR_RETURN(); double v[16]; int t, n = get_values(pname, v, &t); for (int i = 0; i < n; i++) out[i] = v[i] != 0; }
PGLAPI void glGetInteger64v(GLenum pname, s64 *out) { CTX_OR_RETURN(); double v[16]; int t, n = get_values(pname, v, &t); for (int i = 0; i < n; i++) out[i] = (s64)v[i]; }
PGLAPI void glGetIntegeri_v(GLenum pname, GLuint i, GLint *out) { (void)i; glGetIntegerv(pname, out); }
PGLAPI void glGetBooleani_v(GLenum pname, GLuint i, GLboolean *out) { (void)i; glGetBooleanv(pname, out); }

/* ==== selection / feedback: stubs (GL_RENDER only draws) ================= */
PGLAPI GLint glRenderMode(GLenum mode) { CTX_OR_RETURN(0); C->render_mode = mode; return 0; }
PGLAPI void glSelectBuffer(GLsizei n, GLuint *buf) { CTX_OR_RETURN(); C->select_buf = buf; C->select_size = n; }
PGLAPI void glFeedbackBuffer(GLsizei n, GLenum type, GLfloat *buf) { (void)n; (void)type; (void)buf; }
PGLAPI void glInitNames(void) { CTX_OR_RETURN(); C->name_depth = 0; }
PGLAPI void glPushName(GLuint n) { CTX_OR_RETURN(); (void)n; C->name_depth++; }
PGLAPI void glPopName(void) { CTX_OR_RETURN(); if (C->name_depth) C->name_depth--; }
PGLAPI void glLoadName(GLuint n) { (void)n; }
PGLAPI void glPassThrough(GLfloat t) { (void)t; }

/* ==== things that exist and do nothing here ============================== */
PGLAPI void glAccum(GLenum op, GLfloat v) { (void)op; (void)v; }
PGLAPI void glIndexMask(GLuint m) { (void)m; }
PGLAPI void glIndexi(GLint c) { (void)c; }
PGLAPI void glIndexf(GLfloat c) { (void)c; }
PGLAPI void glEdgeFlag(GLboolean f) { (void)f; }
PGLAPI void glEdgeFlagv(const GLboolean *f) { (void)f; }
PGLAPI void glPixelTransferf(GLenum p, GLfloat v) { (void)p; (void)v; }
PGLAPI void glPixelTransferi(GLenum p, GLint v) { (void)p; (void)v; }
PGLAPI void glPixelZoom(GLfloat x, GLfloat y) { CTX_OR_RETURN(); C->a.pixel_zoom[0] = x; C->a.pixel_zoom[1] = y; }
PGLAPI void glGenQueries(GLsizei n, GLuint *ids) { static GLuint next = 1; for (int i = 0; i < n; i++) ids[i] = next++; }
PGLAPI void glDeleteQueries(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
PGLAPI GLboolean glIsQuery(GLuint id) { return id != 0; }
PGLAPI void glBeginQuery(GLenum t, GLuint id) { (void)t; (void)id; }
PGLAPI void glEndQuery(GLenum t) { (void)t; }
PGLAPI void glGetQueryiv(GLenum t, GLenum p, GLint *v) { (void)t; if (p == GL_QUERY_COUNTER_BITS) *v = 32; else *v = 0; }
PGLAPI void glGetQueryObjectiv(GLuint id, GLenum p, GLint *v) { (void)id; *v = p == GL_QUERY_RESULT_AVAILABLE ? 1 : 1; }
PGLAPI void glGetQueryObjectuiv(GLuint id, GLenum p, GLuint *v) { (void)id; *v = p == GL_QUERY_RESULT_AVAILABLE ? 1 : 1; }
