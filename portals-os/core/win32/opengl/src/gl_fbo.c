/*
 * gl_fbo.c - framebuffer objects and renderbuffers (core and EXT names):
 * colour attachments (texture levels, cube faces, renderbuffers), depth /
 * stencil / packed depth-stencil, glBlitFramebuffer.
 */
#include "gl_ctx.h"

drv_image *pgl_attach_image(const gl_attach *a)
{
    if (a->type == GL_TEXTURE && a->tex) return a->tex->img[a->face][a->level].img;
    if (a->type == GL_RENDERBUFFER && a->rb) return a->rb->img;
    return NULL;
}
void pgl_attach_size(const gl_attach *a, int *w, int *h)
{
    *w = *h = 0;
    if (a->type == GL_TEXTURE && a->tex) { *w = a->tex->img[a->face][a->level].w; *h = a->tex->img[a->face][a->level].h; }
    else if (a->type == GL_RENDERBUFFER && a->rb) { *w = a->rb->w; *h = a->rb->h; }
}
void pgl_fbo_detach_tex(gl_context *c, gl_texture *t)
{
    for (int i = 0; i < c->fbos.n; i++) {
        gl_framebuffer *fb = c->fbos.p[i];
        if (!nt_live(fb)) continue;
        for (int k = 0; k < PGL_MAX_DRAWBUFS + 2; k++) {
            gl_attach *a = k < PGL_MAX_DRAWBUFS ? &fb->color[k] : k == PGL_MAX_DRAWBUFS ? &fb->depth : &fb->stencil;
            if (a->tex == t) memset(a, 0, sizeof *a);
        }
    }
}

PGLAPI void glGenFramebuffers(GLsizei n, GLuint *ids) { CTX_OR_RETURN(); if (n <= 0) return; GLuint s = nt_alloc(&C->fbos, n); for (int i = 0; i < n; i++) ids[i] = s + (GLuint)i; }
PGLAPI void glBindFramebuffer(GLenum target, GLuint name)
{
    CTX_OR_RETURN();
    if (target != GL_FRAMEBUFFER && target != GL_DRAW_FRAMEBUFFER && target != GL_READ_FRAMEBUFFER) { pgl_error(GL_INVALID_ENUM); return; }
    gl_framebuffer *fb = NULL;
    if (name) {
        fb = nt_get(&C->fbos, name);
        if (!nt_live(fb)) {
            fb = pgl_zalloc(sizeof *fb); fb->name = name; fb->drawbuf[0] = GL_COLOR_ATTACHMENT0; fb->ndrawbuf = 1; fb->readbuf = GL_COLOR_ATTACHMENT0;
            nt_set(&C->fbos, name, fb);
        }
    }
    if (target != GL_READ_FRAMEBUFFER) C->draw_fbo = fb;
    if (target != GL_DRAW_FRAMEBUFFER) C->read_fbo = fb;
}
PGLAPI void glDeleteFramebuffers(GLsizei n, const GLuint *ids)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        gl_framebuffer *fb = nt_get(&C->fbos, ids[i]);
        if (!ids[i] || !fb) continue;
        nt_set(&C->fbos, ids[i], NULL);
        if (fb == NT_RESERVED) continue;
        C->drv->flush(C->drv);
        if (C->draw_fbo == fb) C->draw_fbo = NULL;
        if (C->read_fbo == fb) C->read_fbo = NULL;
        free(fb);
    }
}
PGLAPI GLboolean glIsFramebuffer(GLuint name) { CTX_OR_RETURN(0); return nt_live(nt_get(&C->fbos, name)); }

static gl_framebuffer *target_fbo(GLenum target)
{
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) return C->draw_fbo;
    if (target == GL_READ_FRAMEBUFFER) return C->read_fbo;
    pgl_error(GL_INVALID_ENUM);
    return NULL;
}
static void attach(GLenum target, GLenum attachment, const gl_attach *a)
{
    gl_framebuffer *fb = target_fbo(target);
    if (!fb) { pgl_error(GL_INVALID_OPERATION); return; }
    C->drv->flush(C->drv);
    if (attachment >= GL_COLOR_ATTACHMENT0 && attachment < GL_COLOR_ATTACHMENT0 + PGL_MAX_DRAWBUFS) fb->color[attachment - GL_COLOR_ATTACHMENT0] = *a;
    else if (attachment == GL_DEPTH_ATTACHMENT) fb->depth = *a;
    else if (attachment == GL_STENCIL_ATTACHMENT) fb->stencil = *a;
    else if (attachment == GL_DEPTH_STENCIL_ATTACHMENT) { fb->depth = *a; fb->stencil = *a; }
    else pgl_error(GL_INVALID_ENUM);
}
PGLAPI void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
    CTX_OR_RETURN();
    gl_attach a;
    memset(&a, 0, sizeof a);
    if (texture) {
        gl_texture *t = pgl_tex_lookup(texture);
        int face = 0;
        if (!t || level < 0 || level >= PGL_MAX_LEVELS) { pgl_error(GL_INVALID_OPERATION); return; }
        pgl_tex_target(textarget, &face);
        a.type = GL_TEXTURE; a.name = texture; a.tex = t; a.level = level; a.face = face;
    }
    attach(target, attachment, &a);
}
PGLAPI void glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level) { glFramebufferTexture2D(target, attachment, GL_TEXTURE_2D, texture, level); }
PGLAPI void glFramebufferTexture1D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) { glFramebufferTexture2D(target, attachment, textarget, texture, level); }
PGLAPI void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb)
{
    CTX_OR_RETURN(); (void)rbtarget;
    gl_attach a;
    memset(&a, 0, sizeof a);
    if (rb) {
        gl_renderbuffer *r = nt_get(&C->sh->renderbuffers, rb);
        if (!nt_live(r)) { pgl_error(GL_INVALID_OPERATION); return; }
        a.type = GL_RENDERBUFFER; a.name = rb; a.rb = r;
    }
    attach(target, attachment, &a);
}
PGLAPI GLenum glCheckFramebufferStatus(GLenum target)
{
    CTX_OR_RETURN(0);
    gl_framebuffer *fb = target_fbo(target);
    if (!fb) return GL_FRAMEBUFFER_COMPLETE;
    int any = 0, w = 0, h = 0;
    for (int k = 0; k < PGL_MAX_DRAWBUFS + 2; k++) {
        const gl_attach *a = k < PGL_MAX_DRAWBUFS ? &fb->color[k] : k == PGL_MAX_DRAWBUFS ? &fb->depth : &fb->stencil;
        if (!a->type) continue;
        if (!pgl_attach_image(a)) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        int iw, ih;
        pgl_attach_size(a, &iw, &ih);
        if (any && (iw != w || ih != h) && C->version_major < 3) return GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_EXT;
        w = iw; h = ih; any = 1;
    }
    if (fb->depth.type && fb->stencil.type && pgl_attach_image(&fb->depth) != pgl_attach_image(&fb->stencil)) return GL_FRAMEBUFFER_UNSUPPORTED;
    return any ? GL_FRAMEBUFFER_COMPLETE : GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
}
PGLAPI void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    gl_framebuffer *fb = target_fbo(target);
    *v = 0;
    if (!fb) { if (pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) *v = GL_FRAMEBUFFER_DEFAULT; else if (pname >= GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE && pname <= GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE) *v = 8; return; }
    const gl_attach *a = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_DEPTH_STENCIL_ATTACHMENT ? &fb->depth : attachment == GL_STENCIL_ATTACHMENT ? &fb->stencil :
                         (attachment >= GL_COLOR_ATTACHMENT0 && attachment < GL_COLOR_ATTACHMENT0 + PGL_MAX_DRAWBUFS) ? &fb->color[attachment - GL_COLOR_ATTACHMENT0] : NULL;
    if (!a) { pgl_error(GL_INVALID_ENUM); return; }
    switch (pname) {
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: *v = (GLint)(a->type ? a->type : GL_NONE); break;
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: *v = (GLint)a->name; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: *v = a->level; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE: *v = a->tex && a->tex->tgt == PGL_TEX_CUBE ? (GLint)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)a->face) : 0; break;
    default: *v = 8;
    }
}

PGLAPI void glGenRenderbuffers(GLsizei n, GLuint *ids) { CTX_OR_RETURN(); if (n <= 0) return; GLuint s = nt_alloc(&C->sh->renderbuffers, n); for (int i = 0; i < n; i++) ids[i] = s + (GLuint)i; }
PGLAPI void glBindRenderbuffer(GLenum target, GLuint name)
{
    CTX_OR_RETURN(); (void)target;
    if (!name) { C->rb = NULL; return; }
    gl_renderbuffer *r = nt_get(&C->sh->renderbuffers, name);
    if (!nt_live(r)) { r = pgl_zalloc(sizeof *r); r->name = name; nt_set(&C->sh->renderbuffers, name, r); }
    C->rb = r;
}
PGLAPI void glDeleteRenderbuffers(GLsizei n, const GLuint *ids)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        gl_renderbuffer *r = nt_get(&C->sh->renderbuffers, ids[i]);
        if (!ids[i] || !r) continue;
        nt_set(&C->sh->renderbuffers, ids[i], NULL);
        if (r == NT_RESERVED) continue;
        if (C->rb == r) C->rb = NULL;
        for (int f = 0; f < C->fbos.n; f++) {
            gl_framebuffer *fb = C->fbos.p[f];
            if (!nt_live(fb)) continue;
            for (int k = 0; k < PGL_MAX_DRAWBUFS + 2; k++) {
                gl_attach *a = k < PGL_MAX_DRAWBUFS ? &fb->color[k] : k == PGL_MAX_DRAWBUFS ? &fb->depth : &fb->stencil;
                if (a->rb == r) memset(a, 0, sizeof *a);
            }
        }
        if (r->img) C->drv->image_destroy(C->drv, r->img);
        free(r);
    }
}
PGLAPI GLboolean glIsRenderbuffer(GLuint name) { CTX_OR_RETURN(0); return nt_live(nt_get(&C->sh->renderbuffers, name)); }
PGLAPI void glRenderbufferStorage(GLenum target, GLenum internal, GLsizei w, GLsizei h)
{
    CTX_OR_RETURN(); (void)target;
    gl_renderbuffer *r = C->rb;
    if (!r) { pgl_error(GL_INVALID_OPERATION); return; }
    if (w < 0 || h < 0 || w > PGL_MAX_TEX_SIZE || h > PGL_MAX_TEX_SIZE) { pgl_error(GL_INVALID_VALUE); return; }
    GLenum base = pgl_base_format(internal);
    if (!base) { pgl_error(GL_INVALID_ENUM); return; }
    int fmt = (base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL || base == GL_STENCIL_INDEX) ? PGL_FMT_D24S8 : PGL_FMT_BGRA8;
    if (r->img) C->drv->image_destroy(C->drv, r->img);
    r->img = (w && h) ? C->drv->image_create(C->drv, w, h, fmt) : NULL;
    r->w = w; r->h = h; r->internal = internal;
}
PGLAPI void glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum internal, GLsizei w, GLsizei h) { (void)samples; glRenderbufferStorage(target, internal, w, h); }
PGLAPI void glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *v)
{
    CTX_OR_RETURN(); (void)target;
    gl_renderbuffer *r = C->rb;
    *v = 0;
    if (!r) { pgl_error(GL_INVALID_OPERATION); return; }
    GLenum base = pgl_base_format(r->internal);
    int depth = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
    switch (pname) {
    case GL_RENDERBUFFER_WIDTH: *v = r->w; break;
    case GL_RENDERBUFFER_HEIGHT: *v = r->h; break;
    case GL_RENDERBUFFER_INTERNAL_FORMAT: *v = (GLint)r->internal; break;
    case GL_RENDERBUFFER_RED_SIZE: case GL_RENDERBUFFER_GREEN_SIZE: case GL_RENDERBUFFER_BLUE_SIZE: case GL_RENDERBUFFER_ALPHA_SIZE: *v = depth ? 0 : 8; break;
    case GL_RENDERBUFFER_DEPTH_SIZE: *v = depth ? 24 : 0; break;
    case GL_RENDERBUFFER_STENCIL_SIZE: *v = base == GL_DEPTH_STENCIL || base == GL_STENCIL_INDEX ? 8 : 0; break;
    case GL_RENDERBUFFER_SAMPLES: *v = 0; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}

PGLAPI void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)
{
    CTX_OR_RETURN();
    for (int pass = 0; pass < 2; pass++) {
        int depth = pass == 1;
        if (!(mask & (depth ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) : GL_COLOR_BUFFER_BIT))) continue;
        drv_image *src, *dst;
        pgl_draw_state ds;
        if (!pgl_build_state(C, &ds, NULL)) continue;
        dst = depth ? ds.depth : ds.color[0];
        if (C->read_fbo) {
            gl_framebuffer *fb = C->read_fbo;
            src = depth ? pgl_attach_image(&fb->depth) : (fb->readbuf >= GL_COLOR_ATTACHMENT0 && fb->readbuf < GL_COLOR_ATTACHMENT0 + PGL_MAX_DRAWBUFS ? pgl_attach_image(&fb->color[fb->readbuf - GL_COLOR_ATTACHMENT0]) : NULL);
        } else src = depth ? C->win_depth : C->win_color;
        if (!src || !dst) continue;
        int sw = sx1 - sx0, sh = sy1 - sy0, dw = dx1 - dx0, dh = dy1 - dy0;
        int asw = sw < 0 ? -sw : sw, ash = sh < 0 ? -sh : sh, adw = dw < 0 ? -dw : dw, adh = dh < 0 ? -dh : dh;
        if (!asw || !ash || !adw || !adh || adw > 16384 || adh > 16384) continue;
        int rx = sw < 0 ? sx1 : sx0, ry = sh < 0 ? sy1 : sy0, wx = dw < 0 ? dx1 : dx0, wy = dh < 0 ? dy1 : dy0;
        u32 *s = malloc((size_t)asw * ash * 4), *d = malloc((size_t)adw * adh * 4);
        C->drv->image_read(C->drv, src, rx, ry, asw, ash, s, asw);
        C->drv->image_read(C->drv, dst, wx, wy, adw, adh, d, adw);
        int flipx = (sw < 0) != (dw < 0), flipy = (sh < 0) != (dh < 0);
        for (int y = 0; y < adh; y++) {
            int syi = (int)(((s64)y * 2 + 1) * ash / (2 * adh));
            if (flipy) syi = ash - 1 - syi;
            for (int x = 0; x < adw; x++) {
                int sxi = (int)(((s64)x * 2 + 1) * asw / (2 * adw));
                if (flipx) sxi = asw - 1 - sxi;
                int ax = wx + x, ay = wy + y;
                if (C->a.scissor_test && (ax < C->a.scissor[0] || ay < C->a.scissor[1] || ax >= C->a.scissor[0] + C->a.scissor[2] || ay >= C->a.scissor[1] + C->a.scissor[3])) continue;
                if (filter == GL_LINEAR && !depth && (asw != adw || ash != adh)) {
                    /* bilinear, clamped to the source rectangle */
                    float fx = ((float)x + 0.5f) * (float)asw / (float)adw - 0.5f, fy = ((float)y + 0.5f) * (float)ash / (float)adh - 0.5f;
                    if (flipx) fx = (float)(asw - 1) - fx;
                    if (flipy) fy = (float)(ash - 1) - fy;
                    int x0 = (int)pgl_floor(fx), y0 = (int)pgl_floor(fy);
                    float ux = fx - (float)x0, uy = fy - (float)y0;
                    int xa = PGL_CLAMP(x0, 0, asw - 1), xb = PGL_CLAMP(x0 + 1, 0, asw - 1), ya = PGL_CLAMP(y0, 0, ash - 1), yb = PGL_CLAMP(y0 + 1, 0, ash - 1);
                    u32 p00 = s[(size_t)ya * asw + xa], p10 = s[(size_t)ya * asw + xb], p01 = s[(size_t)yb * asw + xa], p11 = s[(size_t)yb * asw + xb], o = 0;
                    for (int sh8 = 0; sh8 < 32; sh8 += 8) {
                        float top = (float)((p00 >> sh8) & 255) * (1 - ux) + (float)((p10 >> sh8) & 255) * ux, bot = (float)((p01 >> sh8) & 255) * (1 - ux) + (float)((p11 >> sh8) & 255) * ux;
                        o |= (u32)(top * (1 - uy) + bot * uy + 0.5f) << sh8;
                    }
                    d[(size_t)y * adw + x] = o;
                    continue;
                }
                d[(size_t)y * adw + x] = s[(size_t)syi * asw + sxi];
            }
        }
        C->drv->image_write(C->drv, dst, wx, wy, adw, adh, d, adw);
        free(s); free(d);
    }
}
