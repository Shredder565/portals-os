/*
 * gl_prog.c - shader and program objects (GL 2.0 names; the ARB_shader_objects
 * names resolve to the same functions), uniforms, attribute and fragment
 * output bindings, and the built-in state uniforms (gl_ModelViewMatrix,
 * gl_LightSource[] ...) that the GL fills in before a draw.
 */
#include "gl_ctx.h"

static gl_shader *get_shader(GLuint name) { gl_shader *s = nt_get(&C->sh->shaders, name); return nt_live(s) && s->kind == 1 ? s : NULL; }
gl_program *pgl_program_lookup(GLuint name) { gl_program *p = nt_get(&C->sh->shaders, name); return nt_live(p) && p->kind == 2 ? p : NULL; }

static char *dupstr(const char *s) { size_t n = strlen(s); char *d = malloc(n + 1); memcpy(d, s, n + 1); return d; }

/* ==== shaders ============================================================ */
PGLAPI GLuint glCreateShader(GLenum type)
{
    CTX_OR_RETURN(0);
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) { pgl_error(GL_INVALID_ENUM); return 0; }
    GLuint name = nt_alloc(&C->sh->shaders, 1);
    gl_shader *s = pgl_zalloc(sizeof *s);
    s->name = name; s->kind = 1; s->type = type;
    nt_set(&C->sh->shaders, name, s);
    return name;
}
static void shader_free(gl_shader *s)
{
    nt_set(&C->sh->shaders, s->name, NULL);
    glsl_shader_free(s->sh);
    free(s->src); free(s->log); free(s);
}
PGLAPI void glDeleteShader(GLuint name)
{
    CTX_OR_RETURN();
    if (!name) return;
    gl_shader *s = get_shader(name);
    if (!s) { pgl_error(GL_INVALID_VALUE); return; }
    if (s->refs) s->deleted = 1; else shader_free(s);
}
PGLAPI GLboolean glIsShader(GLuint name) { CTX_OR_RETURN(0); return get_shader(name) != NULL; }
PGLAPI void glShaderSource(GLuint name, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
    CTX_OR_RETURN();
    gl_shader *s = get_shader(name);
    if (!s) { pgl_error(GL_INVALID_VALUE); return; }
    size_t total = 0;
    for (int i = 0; i < count; i++) total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
    char *src = malloc(total + 1);
    size_t o = 0;
    for (int i = 0; i < count; i++) {
        size_t n = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(src + o, strings[i], n);
        o += n;
    }
    src[o] = 0;
    free(s->src);
    s->src = src;
}
PGLAPI void glCompileShader(GLuint name)
{
    CTX_OR_RETURN();
    gl_shader *s = get_shader(name);
    if (!s) { pgl_error(GL_INVALID_VALUE); return; }
    glsl_shader_free(s->sh);
    free(s->log); s->log = NULL;
    s->sh = glsl_compile(s->type == GL_VERTEX_SHADER ? GLSL_VERTEX : GLSL_FRAGMENT, s->src ? s->src : "", &s->log);
    s->compiled = s->sh != NULL;
}
PGLAPI void glGetShaderiv(GLuint name, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    gl_shader *s = get_shader(name);
    if (!s) { pgl_error(GL_INVALID_VALUE); return; }
    switch (pname) {
    case GL_SHADER_TYPE: *v = (GLint)s->type; break;
    case GL_DELETE_STATUS: *v = s->deleted; break;
    case GL_COMPILE_STATUS: *v = s->compiled; break;
    case GL_INFO_LOG_LENGTH: *v = s->log && s->log[0] ? (GLint)strlen(s->log) + 1 : 0; break;
    case GL_SHADER_SOURCE_LENGTH: *v = s->src ? (GLint)strlen(s->src) + 1 : 0; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
static void copy_out(const char *src, GLsizei max, GLsizei *len, GLchar *out)
{
    size_t n = src ? strlen(src) : 0;
    if (max <= 0) { if (len) *len = 0; return; }
    if (n > (size_t)max - 1) n = (size_t)max - 1;
    if (out) { if (n) memcpy(out, src, n); out[n] = 0; }
    if (len) *len = (GLsizei)n;
}
PGLAPI void glGetShaderInfoLog(GLuint name, GLsizei max, GLsizei *len, GLchar *log) { CTX_OR_RETURN(); gl_shader *s = get_shader(name); if (!s) { pgl_error(GL_INVALID_VALUE); return; } copy_out(s->log, max, len, log); }
PGLAPI void glGetShaderSource(GLuint name, GLsizei max, GLsizei *len, GLchar *src) { CTX_OR_RETURN(); gl_shader *s = get_shader(name); if (!s) { pgl_error(GL_INVALID_VALUE); return; } copy_out(s->src, max, len, src); }

/* ==== programs =========================================================== */
PGLAPI GLuint glCreateProgram(void)
{
    CTX_OR_RETURN(0);
    GLuint name = nt_alloc(&C->sh->shaders, 1);
    gl_program *p = pgl_zalloc(sizeof *p);
    p->name = name; p->kind = 2;
    nt_set(&C->sh->shaders, name, p);
    return name;
}
static void program_unlink(gl_context *c, gl_program *p)
{
    if (p->drv) c->drv->program_destroy(c->drv, p->drv);
    glsl_program_free(p->gp);
    free(p->uvals);
    p->drv = NULL; p->gp = NULL; p->uvals = NULL; p->linked = 0;
}
void pgl_program_free(gl_context *c, gl_program *p)
{
    program_unlink(c, p);
    for (int i = 0; i < p->nsh; i++) { gl_shader *s = p->sh[i]; if (--s->refs == 0 && s->deleted) shader_free(s); }
    if (p->ff_vs) { glsl_shader_free(p->ff_vs->sh); free(p->ff_vs); }
    if (p->ff_fs) { glsl_shader_free(p->ff_fs->sh); free(p->ff_fs); }
    for (int i = 0; i < p->nattr_bind; i++) free((char *)p->attr_bind[i].name);
    for (int i = 0; i < p->nfrag_bind; i++) free((char *)p->frag_bind[i].name);
    if (p->name) nt_set(&c->sh->shaders, p->name, NULL);
    free(p->log);
    free(p);
}
PGLAPI void glDeleteProgram(GLuint name)
{
    CTX_OR_RETURN();
    if (!name) return;
    gl_program *p = pgl_program_lookup(name);
    if (!p) { pgl_error(GL_INVALID_VALUE); return; }
    if (C->program == p) { p->deleted = 1; return; }
    pgl_program_free(C, p);
}
PGLAPI GLboolean glIsProgram(GLuint name) { CTX_OR_RETURN(0); return pgl_program_lookup(name) != NULL; }
PGLAPI void glAttachShader(GLuint prog, GLuint shader)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    gl_shader *s = get_shader(shader);
    if (!p || !s) { pgl_error(GL_INVALID_VALUE); return; }
    for (int i = 0; i < p->nsh; i++) if (p->sh[i] == s) { pgl_error(GL_INVALID_OPERATION); return; }
    if (p->nsh >= 8) { pgl_error(GL_INVALID_OPERATION); return; }
    p->sh[p->nsh++] = s; s->refs++;
}
PGLAPI void glDetachShader(GLuint prog, GLuint shader)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    gl_shader *s = get_shader(shader);
    if (!p || !s) { pgl_error(GL_INVALID_VALUE); return; }
    for (int i = 0; i < p->nsh; i++) if (p->sh[i] == s) {
        memmove(&p->sh[i], &p->sh[i + 1], sizeof(gl_shader *) * (size_t)(p->nsh - i - 1));
        p->nsh--;
        if (--s->refs == 0 && s->deleted) shader_free(s);
        return;
    }
    pgl_error(GL_INVALID_OPERATION);
}
PGLAPI void glGetAttachedShaders(GLuint prog, GLsizei max, GLsizei *count, GLuint *out)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    if (!p) { pgl_error(GL_INVALID_VALUE); return; }
    int n = 0;
    for (int i = 0; i < p->nsh && n < max; i++) out[n++] = p->sh[i]->name;
    if (count) *count = n;
}

int pgl_program_link(gl_context *c, gl_program *p)
{
    program_unlink(c, p);
    free(p->log); p->log = NULL;
    gl_shader *vs = NULL, *fs = NULL;
    for (int i = 0; i < p->nsh; i++) {
        gl_shader *s = p->sh[i];
        if (!s->compiled) { p->log = dupstr("ERROR: an attached shader is not compiled\n"); return 0; }
        if (s->type == GL_VERTEX_SHADER) { if (vs) { p->log = dupstr("ERROR: more than one vertex shader object (not supported: put the functions in one shader)\n"); return 0; } vs = s; }
        else { if (fs) { p->log = dupstr("ERROR: more than one fragment shader object (not supported: put the functions in one shader)\n"); return 0; } fs = s; }
    }
    if (!vs && !fs) { p->log = dupstr("ERROR: no shaders attached\n"); return 0; }
    if ((!vs || !fs) && c->core_profile) { p->log = dupstr("ERROR: a program needs a vertex and a fragment shader in the core profile\n"); return 0; }
    glsl_shader *v = vs ? vs->sh : NULL, *f = fs ? fs->sh : NULL;
    if (!v) {                                      /* fixed-function vertex stage */
        if (!p->ff_vs) { p->ff_vs = pgl_zalloc(sizeof(gl_shader)); char *l = NULL; p->ff_vs->sh = glsl_compile(GLSL_VERTEX, pgl_ff_default_vs(), &l); free(l); }
        v = p->ff_vs->sh;
    }
    if (!f) {
        if (!p->ff_fs) { p->ff_fs = pgl_zalloc(sizeof(gl_shader)); char *l = NULL; p->ff_fs->sh = glsl_compile(GLSL_FRAGMENT, pgl_ff_default_fs(), &l); free(l); }
        f = p->ff_fs->sh;
    }
    if (!v || !f) { p->log = dupstr("ERROR: internal: default shader failed to compile\n"); return 0; }
    glsl_binding ab[33], fb[9];
    memcpy(ab, p->attr_bind, sizeof(glsl_binding) * (size_t)p->nattr_bind); ab[p->nattr_bind].name = NULL;
    memcpy(fb, p->frag_bind, sizeof(glsl_binding) * (size_t)p->nfrag_bind); fb[p->nfrag_bind].name = NULL;
    p->gp = glsl_link(v, f, ab, fb, &p->log);
    if (!p->gp) return 0;
    p->drv = c->drv->program_create(c->drv, p->gp);
    p->uvals = pgl_zalloc(sizeof(float[4]) * (size_t)(p->gp->nslots + 1));
    memcpy(p->uvals, p->gp->init, sizeof(float[4]) * (size_t)p->gp->nslots);
    p->linked = 1;
    return 1;
}
PGLAPI void glLinkProgram(GLuint name)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(name);
    if (!p) { pgl_error(GL_INVALID_VALUE); return; }
    pgl_program_link(C, p);
}
PGLAPI void glUseProgram(GLuint name)
{
    CTX_OR_RETURN(); DL(DL_USEPROGRAM, 1, DI(name));
    gl_program *p = NULL;
    if (name) {
        p = pgl_program_lookup(name);
        if (!p) { pgl_error(GL_INVALID_VALUE); return; }
        if (!p->linked) { pgl_error(GL_INVALID_OPERATION); return; }
    }
    gl_program *old = C->program;
    C->program = p;
    if (old && old != p && old->deleted) pgl_program_free(C, old);
}
PGLAPI void glValidateProgram(GLuint name) { CTX_OR_RETURN(); gl_program *p = pgl_program_lookup(name); if (p) p->validated = p->linked; }
PGLAPI void glGetProgramiv(GLuint name, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(name);
    if (!p) { pgl_error(GL_INVALID_VALUE); return; }
    int n = 0, maxlen = 0;
    switch (pname) {
    case GL_DELETE_STATUS: *v = p->deleted; break;
    case GL_LINK_STATUS: *v = p->linked; break;
    case GL_VALIDATE_STATUS: *v = p->validated; break;
    case GL_INFO_LOG_LENGTH: *v = p->log && p->log[0] ? (GLint)strlen(p->log) + 1 : 0; break;
    case GL_ATTACHED_SHADERS: *v = p->nsh; break;
    case GL_ACTIVE_UNIFORMS: case GL_ACTIVE_UNIFORM_MAX_LENGTH:
        if (p->gp) for (int i = 0; i < p->gp->nuniforms; i++) if (p->gp->uniforms[i].active) { n++; int l = (int)strlen(p->gp->uniforms[i].name) + 1; if (l > maxlen) maxlen = l; }
        *v = pname == GL_ACTIVE_UNIFORMS ? n : maxlen;
        break;
    case GL_ACTIVE_ATTRIBUTES: case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH:
        if (p->gp) for (int i = 0; i < p->gp->nattribs; i++) { n++; int l = (int)strlen(p->gp->attribs[i].name) + 1; if (l > maxlen) maxlen = l; }
        *v = pname == GL_ACTIVE_ATTRIBUTES ? n : maxlen;
        break;
    case GL_ACTIVE_UNIFORM_BLOCKS: case GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH: case GL_TRANSFORM_FEEDBACK_VARYINGS: *v = 0; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetProgramInfoLog(GLuint name, GLsizei max, GLsizei *len, GLchar *log) { CTX_OR_RETURN(); gl_program *p = pgl_program_lookup(name); if (!p) { pgl_error(GL_INVALID_VALUE); return; } copy_out(p->log, max, len, log); }

static void add_binding(glsl_binding *tab, int *n, int max, const char *name, int loc)
{
    for (int i = 0; i < *n; i++) if (!strcmp(tab[i].name, name)) { tab[i].loc = loc; return; }
    if (*n >= max) return;
    tab[*n].name = dupstr(name); tab[*n].loc = loc; (*n)++;
}
PGLAPI void glBindAttribLocation(GLuint prog, GLuint index, const GLchar *name)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    if (!p || index >= PGL_MAX_ATTRIBS) { pgl_error(GL_INVALID_VALUE); return; }
    add_binding(p->attr_bind, &p->nattr_bind, 32, name, (int)index);
}
PGLAPI void glBindFragDataLocation(GLuint prog, GLuint index, const GLchar *name)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    if (!p || index >= PGL_MAX_DRAWBUFS) { pgl_error(GL_INVALID_VALUE); return; }
    add_binding(p->frag_bind, &p->nfrag_bind, 8, name, (int)index);
}
PGLAPI GLint glGetAttribLocation(GLuint prog, const GLchar *name)
{
    CTX_OR_RETURN(-1);
    gl_program *p = pgl_program_lookup(prog);
    if (!p || !p->gp) { pgl_error(GL_INVALID_OPERATION); return -1; }
    for (int i = 0; i < p->gp->nattribs; i++) if (!strcmp(p->gp->attribs[i].name, name)) return p->gp->attribs[i].location;
    return -1;
}
PGLAPI GLint glGetFragDataLocation(GLuint prog, const GLchar *name)
{
    CTX_OR_RETURN(-1);
    gl_program *p = pgl_program_lookup(prog);
    if (!p || !p->gp) { pgl_error(GL_INVALID_OPERATION); return -1; }
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) if (p->gp->frag_out_names[i] && !strcmp(p->gp->frag_out_names[i], name)) return i;
    return -1;
}
PGLAPI void glGetActiveAttrib(GLuint prog, GLuint index, GLsizei max, GLsizei *len, GLint *size, GLenum *type, GLchar *name)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    if (!p || !p->gp || (int)index >= p->gp->nattribs) { pgl_error(GL_INVALID_VALUE); return; }
    copy_out(p->gp->attribs[index].name, max, len, name);
    if (size) *size = 1;
    if (type) *type = p->gp->attribs[index].gltype;
}

/* ---- uniform locations: the active uniforms' elements, numbered in order ---- */
static const pgl_uniform *loc_uniform(const gl_program *p, GLint loc, int *elem)
{
    if (!p || !p->gp || loc < 0) return NULL;
    int base = 0;
    for (int i = 0; i < p->gp->nuniforms; i++) {
        const pgl_uniform *u = &p->gp->uniforms[i];
        if (!u->active) continue;
        if (loc < base + u->size) { *elem = loc - base; return u; }
        base += u->size;
    }
    return NULL;
}
PGLAPI GLint glGetUniformLocation(GLuint prog, const GLchar *name)
{
    CTX_OR_RETURN(-1);
    gl_program *p = pgl_program_lookup(prog);
    if (!p || !p->gp) { pgl_error(GL_INVALID_OPERATION); return -1; }
    int elem = 0, idx = glsl_find_uniform(p->gp, name, &elem);
    if (idx < 0) return -1;
    int base = 0;
    for (int i = 0; i < idx; i++) if (p->gp->uniforms[i].active) base += p->gp->uniforms[i].size;
    return base + elem;
}
PGLAPI void glGetActiveUniform(GLuint prog, GLuint index, GLsizei max, GLsizei *len, GLint *size, GLenum *type, GLchar *name)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    if (!p || !p->gp) { pgl_error(GL_INVALID_VALUE); return; }
    int n = 0;
    for (int i = 0; i < p->gp->nuniforms; i++) {
        const pgl_uniform *u = &p->gp->uniforms[i];
        if (!u->active) continue;
        if (n++ == (int)index) { copy_out(u->name, max, len, name); if (size) *size = u->size; if (type) *type = u->gltype; return; }
    }
    pgl_error(GL_INVALID_VALUE);
}
PGLAPI GLuint glGetUniformBlockIndex(GLuint prog, const GLchar *name) { (void)prog; (void)name; return 0xFFFFFFFFu; }
PGLAPI void glUniformBlockBinding(GLuint prog, GLuint index, GLuint binding) { (void)prog; (void)index; (void)binding; }

/* set `count` elements of `comps` components from floats; mat: cols x rows */
static void set_uniform(GLint loc, int count, int comps, const float *v, int cols, int transpose, int from_int)
{
    gl_program *p = C->program;
    int elem;
    if (loc == -1) return;
    const pgl_uniform *u = loc_uniform(p, loc, &elem);
    if (!u) { pgl_error(GL_INVALID_OPERATION); return; }
    if (count < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (elem + count > u->size) count = u->size - elem;
    if (cols > 1) {
        if (u->cols != cols || u->rows != comps / cols) { pgl_error(GL_INVALID_OPERATION); return; }
        int rows = u->rows;
        for (int e = 0; e < count; e++)
            for (int c = 0; c < cols; c++)
                for (int r = 0; r < rows; r++)
                    p->uvals[u->slot + (elem + e) * u->stride + c][r] = transpose ? v[e * comps + r * cols + c] : v[e * comps + c * rows + r];
        return;
    }
    if (u->cols > 1) { pgl_error(GL_INVALID_OPERATION); return; }
    if (u->base == 3) { if (!from_int || comps != 1) { pgl_error(GL_INVALID_OPERATION); return; } }
    else if (u->rows != comps) { pgl_error(GL_INVALID_OPERATION); return; }
    for (int e = 0; e < count; e++)
        for (int k = 0; k < comps; k++) {
            float x = v[e * comps + k];
            if (u->base == 2) x = x != 0 ? 1.0f : 0.0f;
            else if (u->base == 1 || u->base == 4) x = pgl_trunc(x);
            p->uvals[u->slot + (elem + e) * u->stride][k] = x;
        }
}
#define UF(n, ...) { float v[] = { __VA_ARGS__ }; CTX_OR_RETURN(); set_uniform(loc, 1, n, v, 1, 0, 0); }
#define UI_(n, ...) { float v[] = { __VA_ARGS__ }; CTX_OR_RETURN(); set_uniform(loc, 1, n, v, 1, 0, 1); }
PGLAPI void glUniform1f(GLint loc, GLfloat x) UF(1, x)
PGLAPI void glUniform2f(GLint loc, GLfloat x, GLfloat y) UF(2, x, y)
PGLAPI void glUniform3f(GLint loc, GLfloat x, GLfloat y, GLfloat z) UF(3, x, y, z)
PGLAPI void glUniform4f(GLint loc, GLfloat x, GLfloat y, GLfloat z, GLfloat w) UF(4, x, y, z, w)
PGLAPI void glUniform1i(GLint loc, GLint x) UI_(1, (float)x)
PGLAPI void glUniform2i(GLint loc, GLint x, GLint y) UI_(2, (float)x, (float)y)
PGLAPI void glUniform3i(GLint loc, GLint x, GLint y, GLint z) UI_(3, (float)x, (float)y, (float)z)
PGLAPI void glUniform4i(GLint loc, GLint x, GLint y, GLint z, GLint w) UI_(4, (float)x, (float)y, (float)z, (float)w)
PGLAPI void glUniform1ui(GLint loc, GLuint x) UI_(1, (float)x)
PGLAPI void glUniform2ui(GLint loc, GLuint x, GLuint y) UI_(2, (float)x, (float)y)
PGLAPI void glUniform3ui(GLint loc, GLuint x, GLuint y, GLuint z) UI_(3, (float)x, (float)y, (float)z)
PGLAPI void glUniform4ui(GLint loc, GLuint x, GLuint y, GLuint z, GLuint w) UI_(4, (float)x, (float)y, (float)z, (float)w)
#define UFV(n) { CTX_OR_RETURN(); set_uniform(loc, count, n, v, 1, 0, 0); }
PGLAPI void glUniform1fv(GLint loc, GLsizei count, const GLfloat *v) UFV(1)
PGLAPI void glUniform2fv(GLint loc, GLsizei count, const GLfloat *v) UFV(2)
PGLAPI void glUniform3fv(GLint loc, GLsizei count, const GLfloat *v) UFV(3)
PGLAPI void glUniform4fv(GLint loc, GLsizei count, const GLfloat *v) UFV(4)
static void uniform_iv(GLint loc, int count, int n, const GLint *v)
{
    if (count <= 0 || count > 65536) return;
    float *f = malloc(sizeof(float) * (size_t)count * (size_t)n);
    for (int i = 0; i < count * n; i++) f[i] = (float)v[i];
    set_uniform(loc, count, n, f, 1, 0, 1);
    free(f);
}
PGLAPI void glUniform1iv(GLint loc, GLsizei count, const GLint *v) { CTX_OR_RETURN(); uniform_iv(loc, count, 1, v); }
PGLAPI void glUniform2iv(GLint loc, GLsizei count, const GLint *v) { CTX_OR_RETURN(); uniform_iv(loc, count, 2, v); }
PGLAPI void glUniform3iv(GLint loc, GLsizei count, const GLint *v) { CTX_OR_RETURN(); uniform_iv(loc, count, 3, v); }
PGLAPI void glUniform4iv(GLint loc, GLsizei count, const GLint *v) { CTX_OR_RETURN(); uniform_iv(loc, count, 4, v); }
PGLAPI void glUniform1uiv(GLint loc, GLsizei count, const GLuint *v) { CTX_OR_RETURN(); uniform_iv(loc, count, 1, (const GLint *)v); }
#define UMV(c, r) { CTX_OR_RETURN(); set_uniform(loc, count, (c) * (r), v, c, transpose, 0); }
PGLAPI void glUniformMatrix2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(2, 2)
PGLAPI void glUniformMatrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(3, 3)
PGLAPI void glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(4, 4)
PGLAPI void glUniformMatrix2x3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(2, 3)
PGLAPI void glUniformMatrix3x2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(3, 2)
PGLAPI void glUniformMatrix2x4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(2, 4)
PGLAPI void glUniformMatrix4x2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(4, 2)
PGLAPI void glUniformMatrix3x4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(3, 4)
PGLAPI void glUniformMatrix4x3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v) UMV(4, 3)
PGLAPI void glGetUniformfv(GLuint prog, GLint loc, GLfloat *out)
{
    CTX_OR_RETURN();
    gl_program *p = pgl_program_lookup(prog);
    int elem;
    const pgl_uniform *u = loc_uniform(p, loc, &elem);
    if (!u) { pgl_error(GL_INVALID_OPERATION); return; }
    for (int c = 0; c < u->cols; c++) for (int r = 0; r < u->rows; r++) out[c * u->rows + r] = p->uvals[u->slot + elem * u->stride + c][r];
}
PGLAPI void glGetUniformiv(GLuint prog, GLint loc, GLint *out)
{
    CTX_OR_RETURN();
    float f[16] = { 0 };
    gl_program *p = pgl_program_lookup(prog);
    int elem;
    const pgl_uniform *u = loc_uniform(p, loc, &elem);
    if (!u) { pgl_error(GL_INVALID_OPERATION); return; }
    glGetUniformfv(prog, loc, f);
    for (int i = 0; i < u->cols * u->rows; i++) out[i] = (GLint)f[i];
}

/* ---- ARB_shader_objects names that differ from the 2.0 ones ---- */
PGLAPI GLuint glCreateShaderObjectARB(GLenum type) { return glCreateShader(type); }
PGLAPI GLuint glCreateProgramObjectARB(void) { return glCreateProgram(); }
PGLAPI void glAttachObjectARB(GLuint p, GLuint s) { glAttachShader(p, s); }
PGLAPI void glDetachObjectARB(GLuint p, GLuint s) { glDetachShader(p, s); }
PGLAPI void glUseProgramObjectARB(GLuint p) { glUseProgram(p); }
PGLAPI void glDeleteObjectARB(GLuint o) { CTX_OR_RETURN(); if (get_shader(o)) glDeleteShader(o); else glDeleteProgram(o); }
PGLAPI void glGetObjectParameterivARB(GLuint o, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    if (pname == GL_OBJECT_COMPILE_STATUS_ARB) pname = GL_COMPILE_STATUS; else if (pname == GL_OBJECT_LINK_STATUS_ARB) pname = GL_LINK_STATUS;
    else if (pname == GL_OBJECT_INFO_LOG_LENGTH_ARB) pname = GL_INFO_LOG_LENGTH; else if (pname == GL_OBJECT_VALIDATE_STATUS_ARB) pname = GL_VALIDATE_STATUS;
    else if (pname == GL_OBJECT_ACTIVE_UNIFORMS_ARB) pname = GL_ACTIVE_UNIFORMS; else if (pname == GL_OBJECT_DELETE_STATUS_ARB) pname = GL_DELETE_STATUS;
    if (get_shader(o)) glGetShaderiv(o, pname, v); else glGetProgramiv(o, pname, v);
}
PGLAPI void glGetInfoLogARB(GLuint o, GLsizei max, GLsizei *len, GLchar *log) { CTX_OR_RETURN(); if (get_shader(o)) glGetShaderInfoLog(o, max, len, log); else glGetProgramInfoLog(o, max, len, log); }
PGLAPI GLuint glGetHandleARB(GLenum pname) { CTX_OR_RETURN(0); (void)pname; return C->program ? C->program->name : 0; }

/* ==== built-in state uniforms ============================================ */
static void put_mat(float (*dst)[4], const float *m) { memcpy(dst, m, 64); }

void pgl_fill_state_uniforms(gl_context *c, gl_program *p)
{
    const glsl_program *gp = p->gp;
    if (!(gp->state_mask[0] | gp->state_mask[1])) return;
    gl_attribs *a = &c->a;
    const float *mv = MTOP(&c->modelview), *pr = MTOP(&c->projection);
    float mvp[16], t[16];
    mat_mul(mvp, pr, mv);
    for (int i = 0; i < gp->nuniforms; i++) {
        const pgl_uniform *u = &gp->uniforms[i];
        if (!u->state) continue;
        float (*d)[4] = &p->uvals[u->slot];
        int st = u->state;
        switch (st) {
        case PGL_STATE_MV: put_mat(d, mv); break;
        case PGL_STATE_P: put_mat(d, pr); break;
        case PGL_STATE_MVP: put_mat(d, mvp); break;
        case PGL_STATE_TEXMAT: for (int k = 0; k < MAX_TEX_UNITS; k++) put_mat(d + k * 4, MTOP(&c->texmat[k])); break;
        case PGL_STATE_MV_INV: mat_invert(t, mv); put_mat(d, t); break;
        case PGL_STATE_P_INV: mat_invert(t, pr); put_mat(d, t); break;
        case PGL_STATE_MVP_INV: mat_invert(t, mvp); put_mat(d, t); break;
        case PGL_STATE_MV_T: mat_transpose(t, mv); put_mat(d, t); break;
        case PGL_STATE_P_T: mat_transpose(t, pr); put_mat(d, t); break;
        case PGL_STATE_MVP_T: mat_transpose(t, mvp); put_mat(d, t); break;
        case PGL_STATE_MV_INVT: mat_invert(t, mv); mat_transpose(t, t); put_mat(d, t); break;
        case PGL_STATE_P_INVT: mat_invert(t, pr); mat_transpose(t, t); put_mat(d, t); break;
        case PGL_STATE_MVP_INVT: mat_invert(t, mvp); mat_transpose(t, t); put_mat(d, t); break;
        case PGL_STATE_NORMALMAT: case PGL_STATE_NORMALSCALE: {
            float m3[9] = { mv[0], mv[1], mv[2], mv[4], mv[5], mv[6], mv[8], mv[9], mv[10] }, inv[9];
            extern float sw_mat_inverse(const float *m, float *out, int n);
            if (sw_mat_inverse(m3, inv, 3) == 0) { memset(inv, 0, sizeof inv); inv[0] = inv[4] = inv[8] = 1; }
            if (st == PGL_STATE_NORMALMAT) {
                /* transpose of the inverse: column c of the result is row c of inv */
                for (int cc = 0; cc < 3; cc++) { d[cc][0] = inv[0 * 3 + cc]; d[cc][1] = inv[1 * 3 + cc]; d[cc][2] = inv[2 * 3 + cc]; d[cc][3] = 0; }
            } else {
                float l = pgl_sqrt(inv[2] * inv[2] + inv[5] * inv[5] + inv[8] * inv[8]);
                d[0][0] = l > 0 ? 1.0f / l : 1.0f;
            }
            break;
        }
        case PGL_STATE_LIGHT:
            for (int k = 0; k < MAX_LIGHTS; k++) {
                const gl_light *l = &a->light[k];
                float (*q)[4] = d + k * 12;
                memcpy(q[0], l->ambient, 16); memcpy(q[1], l->diffuse, 16); memcpy(q[2], l->specular, 16); memcpy(q[3], l->position, 16);
                float px = l->position[0], py = l->position[1], pz = l->position[2], len = pgl_sqrt(px * px + py * py + pz * pz);
                if (len > 0) { px /= len; py /= len; pz /= len; }
                pz += 1.0f;
                len = pgl_sqrt(px * px + py * py + pz * pz);
                if (len > 0) { px /= len; py /= len; pz /= len; }
                q[4][0] = px; q[4][1] = py; q[4][2] = pz; q[4][3] = 0;
                q[5][0] = l->spot_dir[0]; q[5][1] = l->spot_dir[1]; q[5][2] = l->spot_dir[2];
                q[6][0] = l->spot_exp; q[7][0] = l->spot_cutoff;
                q[8][0] = l->spot_cutoff == 180.0f ? -1.0f : pgl_cos(l->spot_cutoff * 0.017453292519943295f);
                q[9][0] = l->att[0]; q[10][0] = l->att[1]; q[11][0] = l->att[2];
            }
            break;
        case PGL_STATE_MATERIAL_F: case PGL_STATE_MATERIAL_B: {
            const gl_material *m = &a->mat[st == PGL_STATE_MATERIAL_B];
            memcpy(d[0], m->emission, 16); memcpy(d[1], m->ambient, 16); memcpy(d[2], m->diffuse, 16); memcpy(d[3], m->specular, 16); d[4][0] = m->shininess;
            break;
        }
        case PGL_STATE_LIGHTMODEL: memcpy(d[0], a->lm_ambient, 16); break;
        case PGL_STATE_LMPROD_F: case PGL_STATE_LMPROD_B: {
            const gl_material *m = &a->mat[st == PGL_STATE_LMPROD_B];
            for (int k = 0; k < 3; k++) d[0][k] = m->emission[k] + m->ambient[k] * a->lm_ambient[k];
            d[0][3] = m->diffuse[3];
            break;
        }
        case PGL_STATE_LPROD_F: case PGL_STATE_LPROD_B: {
            const gl_material *m = &a->mat[st == PGL_STATE_LPROD_B];
            for (int k = 0; k < MAX_LIGHTS; k++) {
                const gl_light *l = &a->light[k];
                for (int q = 0; q < 4; q++) { d[k * 3][q] = m->ambient[q] * l->ambient[q]; d[k * 3 + 1][q] = m->diffuse[q] * l->diffuse[q]; d[k * 3 + 2][q] = m->specular[q] * l->specular[q]; }
            }
            break;
        }
        case PGL_STATE_DEPTHRANGE: d[0][0] = a->depth_near; d[1][0] = a->depth_far; d[2][0] = a->depth_far - a->depth_near; break;
        case PGL_STATE_CLIPPLANE: for (int k = 0; k < MAX_CLIP; k++) memcpy(d[k], a->clip_plane[k], 16); break;
        case PGL_STATE_POINT: d[0][0] = a->point_size; d[1][0] = 1; d[2][0] = 2048; d[3][0] = 1; d[4][0] = 1; d[5][0] = 0; d[6][0] = 0; break;
        case PGL_STATE_TEXENVCOLOR: for (int k = 0; k < MAX_TEX_UNITS; k++) memcpy(d[k], a->unit[k].env_color, 16); break;
        case PGL_STATE_EYEPLANE_S: case PGL_STATE_EYEPLANE_T: case PGL_STATE_EYEPLANE_R: case PGL_STATE_EYEPLANE_Q:
            for (int k = 0; k < MAX_TEX_UNITS; k++) memcpy(d[k], a->unit[k].eye_plane[st - PGL_STATE_EYEPLANE_S], 16);
            break;
        case PGL_STATE_OBJPLANE_S: case PGL_STATE_OBJPLANE_T: case PGL_STATE_OBJPLANE_R: case PGL_STATE_OBJPLANE_Q:
            for (int k = 0; k < MAX_TEX_UNITS; k++) memcpy(d[k], a->unit[k].obj_plane[st - PGL_STATE_OBJPLANE_S], 16);
            break;
        case PGL_STATE_FOG:
            memcpy(d[0], a->fog_color, 16); d[1][0] = a->fog_density; d[2][0] = a->fog_start; d[3][0] = a->fog_end;
            d[4][0] = a->fog_end != a->fog_start ? 1.0f / (a->fog_end - a->fog_start) : 0.0f;
            break;
        case PGL_STATE_PRIV_ALPHAREF: d[0][0] = a->alpha_ref; break;
        }
    }
}
