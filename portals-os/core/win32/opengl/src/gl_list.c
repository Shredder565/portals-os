/*
 * gl_list.c - display lists. A list is a flat array of (opcode, argument
 * count, arguments) recorded by the DL() macro at the top of the calls that
 * may be compiled; glCallList replays it through the same public functions.
 * Vertex data inside glBegin/glEnd is recorded per attribute, so a list of
 * geometry (the common use) replays as immediate mode.
 */
#include "gl_ctx.h"

void pgl_dl_vertex(float x, float y, float z, float w);
void pgl_dl_attr(int slot, float x, float y, float z, float w);

int dl_rec(int op, int n, const dlarg *args)
{
    gl_context *c = C;
    if (c->dl_depth) return 0;                       /* replaying: the calls are not recorded again */
    gl_list *l = c->dl_cur;
    if (l->n + n + 2 > l->cap) { l->cap = (l->n + n + 2) * 2 + 64; l->ops = realloc(l->ops, sizeof(dlarg) * (size_t)l->cap); }
    l->ops[l->n++].i = op;
    l->ops[l->n++].i = n;
    memcpy(&l->ops[l->n], args, sizeof(dlarg) * (size_t)n);
    l->n += n;
    return c->dl_mode == GL_COMPILE;
}

static void dl_exec(const gl_list *l)
{
    const dlarg *o = l->ops;
    for (int i = 0; i < l->n;) {
        int op = o[i].i, n = o[i + 1].i;
        const dlarg *a = &o[i + 2];
        i += n + 2;
        float f4[4], m[16];
        double d4[4];
        switch (op) {
        case DL_BEGIN: glBegin(a[0].u); break;
        case DL_END: glEnd(); break;
        case DL_VERTEX: pgl_dl_vertex(a[0].f, a[1].f, a[2].f, a[3].f); break;
        case DL_ATTR: pgl_dl_attr(a[0].i, a[1].f, a[2].f, a[3].f, a[4].f); break;
        case DL_MATERIAL: for (int k = 0; k < 4; k++) f4[k] = a[2 + k].f; glMaterialfv(a[0].u, a[1].u, f4); break;
        case DL_LIGHT: for (int k = 0; k < 4; k++) f4[k] = a[2 + k].f; glLightfv(a[0].u, a[1].u, f4); break;
        case DL_LIGHTMODEL: for (int k = 0; k < 4; k++) f4[k] = a[1 + k].f; glLightModelfv(a[0].u, f4); break;
        case DL_COLORMATERIAL: glColorMaterial(a[0].u, a[1].u); break;
        case DL_SHADEMODEL: glShadeModel(a[0].u); break;
        case DL_ENABLE: glEnable(a[0].u); break;
        case DL_DISABLE: glDisable(a[0].u); break;
        case DL_MATRIXMODE: glMatrixMode(a[0].u); break;
        case DL_LOADIDENTITY: glLoadIdentity(); break;
        case DL_LOADMATRIX: for (int k = 0; k < 16; k++) m[k] = a[k].f; glLoadMatrixf(m); break;
        case DL_MULTMATRIX: for (int k = 0; k < 16; k++) m[k] = a[k].f; glMultMatrixf(m); break;
        case DL_PUSHMATRIX: glPushMatrix(); break;
        case DL_POPMATRIX: glPopMatrix(); break;
        case DL_BINDTEXTURE: glBindTexture(a[0].u, a[1].u); break;
        case DL_TEXENV: for (int k = 0; k < 4; k++) f4[k] = a[2 + k].f; glTexEnvfv(a[0].u, a[1].u, f4); break;
        case DL_TEXGEN: for (int k = 0; k < 4; k++) f4[k] = a[2 + k].f; glTexGenfv(a[0].u, a[1].u, f4); break;
        case DL_TEXPARAM: glTexParameterf(a[0].u, a[1].u, a[2].f); break;
        case DL_BLENDFUNC: glBlendFuncSeparate(a[0].u, a[1].u, a[2].u, a[3].u); break;
        case DL_BLENDEQ: glBlendEquationSeparate(a[0].u, a[1].u); break;
        case DL_BLENDCOLOR: glBlendColor(a[0].f, a[1].f, a[2].f, a[3].f); break;
        case DL_DEPTHFUNC: glDepthFunc(a[0].u); break;
        case DL_DEPTHMASK: glDepthMask((GLboolean)a[0].i); break;
        case DL_DEPTHRANGE: glDepthRange(a[0].f, a[1].f); break;
        case DL_ALPHAFUNC: glAlphaFunc(a[0].u, a[1].f); break;
        case DL_CULLFACE: glCullFace(a[0].u); break;
        case DL_FRONTFACE: glFrontFace(a[0].u); break;
        case DL_POLYGONMODE: glPolygonMode(a[0].u, a[1].u); break;
        case DL_POLYGONOFFSET: glPolygonOffset(a[0].f, a[1].f); break;
        case DL_LINEWIDTH: glLineWidth(a[0].f); break;
        case DL_POINTSIZE: glPointSize(a[0].f); break;
        case DL_CLEAR: glClear(a[0].u); break;
        case DL_CLEARCOLOR: glClearColor(a[0].f, a[1].f, a[2].f, a[3].f); break;
        case DL_CLEARDEPTH: glClearDepth(a[0].f); break;
        case DL_CLEARSTENCIL: glClearStencil(a[0].i); break;
        case DL_VIEWPORT: glViewport(a[0].i, a[1].i, a[2].i, a[3].i); break;
        case DL_SCISSOR: glScissor(a[0].i, a[1].i, a[2].i, a[3].i); break;
        case DL_COLORMASK: glColorMask((GLboolean)a[0].i, (GLboolean)a[1].i, (GLboolean)a[2].i, (GLboolean)a[3].i); break;
        case DL_STENCILFUNC: glStencilFuncSeparate(a[0].u, a[1].u, a[2].i, a[3].u); break;
        case DL_STENCILOP: glStencilOpSeparate(a[0].u, a[1].u, a[2].u, a[3].u); break;
        case DL_STENCILMASK: glStencilMaskSeparate(a[0].u, a[1].u); break;
        case DL_LOGICOP: glLogicOp(a[0].u); break;
        case DL_FOG: for (int k = 0; k < 4; k++) f4[k] = a[1 + k].f; glFogfv(a[0].u, f4); break;
        case DL_CALLLIST: glCallList(a[0].u); break;
        case DL_PUSHATTRIB: glPushAttrib(a[0].u); break;
        case DL_POPATTRIB: glPopAttrib(); break;
        case DL_ACTIVETEXTURE: glActiveTexture(a[0].u); break;
        case DL_CLIPPLANE: for (int k = 0; k < 4; k++) d4[k] = a[1 + k].f; glClipPlane(a[0].u, d4); break;
        case DL_USEPROGRAM: glUseProgram(a[0].u); break;
        }
    }
}

PGLAPI GLuint glGenLists(GLsizei range)
{
    CTX_OR_RETURN(0);
    if (range <= 0) return 0;
    GLuint s = nt_alloc(&C->sh->lists, range);
    for (int i = 0; i < range; i++) nt_set(&C->sh->lists, s + (GLuint)i, pgl_zalloc(sizeof(gl_list)));
    return s;
}
PGLAPI void glNewList(GLuint name, GLenum mode)
{
    CTX_OR_RETURN();
    if (!name) { pgl_error(GL_INVALID_VALUE); return; }
    if (C->dl_cur || C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; }
    if (mode != GL_COMPILE && mode != GL_COMPILE_AND_EXECUTE) { pgl_error(GL_INVALID_ENUM); return; }
    C->dl_cur = pgl_zalloc(sizeof(gl_list)); C->dl_name = name; C->dl_mode = mode;
}
PGLAPI void glEndList(void)
{
    CTX_OR_RETURN();
    if (!C->dl_cur) { pgl_error(GL_INVALID_OPERATION); return; }
    gl_list *old = nt_get(&C->sh->lists, C->dl_name);
    if (nt_live(old)) { free(old->ops); free(old); }
    nt_set(&C->sh->lists, C->dl_name, C->dl_cur);
    C->dl_cur = NULL; C->dl_name = 0; C->dl_mode = 0;
}
PGLAPI void glCallList(GLuint name)
{
    CTX_OR_RETURN(); DL(DL_CALLLIST, 1, DI(name));
    gl_list *l = nt_get(&C->sh->lists, name);
    if (!nt_live(l) || C->dl_depth >= 64) return;
    C->dl_depth++;
    dl_exec(l);
    C->dl_depth--;
}
PGLAPI void glCallLists(GLsizei n, GLenum type, const void *lists)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        GLuint v;
        switch (type) {
        case GL_UNSIGNED_BYTE: v = ((const u8 *)lists)[i]; break;
        case GL_BYTE: v = (GLuint)((const s8 *)lists)[i]; break;
        case GL_UNSIGNED_SHORT: v = ((const u16 *)lists)[i]; break;
        case GL_SHORT: v = (GLuint)((const s16 *)lists)[i]; break;
        case GL_FLOAT: v = (GLuint)((const float *)lists)[i]; break;
        default: v = ((const GLuint *)lists)[i]; break;
        }
        glCallList((GLuint)C->a.list_base + v);
    }
}
PGLAPI void glDeleteLists(GLuint list, GLsizei range)
{
    CTX_OR_RETURN();
    for (int i = 0; i < range; i++) {
        gl_list *l = nt_get(&C->sh->lists, list + (GLuint)i);
        if (!l) continue;
        nt_set(&C->sh->lists, list + (GLuint)i, NULL);
        if (l != NT_RESERVED) { free(l->ops); free(l); }
    }
}
PGLAPI GLboolean glIsList(GLuint name) { CTX_OR_RETURN(0); return nt_live(nt_get(&C->sh->lists, name)); }
PGLAPI void glListBase(GLuint base) { CTX_OR_RETURN(); C->a.list_base = (int)base; }
