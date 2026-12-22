/*
 * gl_matrix.c - matrix stacks and the fixed-function transform calls.
 * Matrices are column-major float[16] as in OpenGL.
 */
#include "gl_ctx.h"

void mat_identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.0f; }
void mat_mul(float *out, const float *a, const float *b)
{
    float r[16];
    for (int c = 0; c < 4; c++)
        for (int w = 0; w < 4; w++)
            r[c * 4 + w] = a[w] * b[c * 4] + a[4 + w] * b[c * 4 + 1] + a[8 + w] * b[c * 4 + 2] + a[12 + w] * b[c * 4 + 3];
    memcpy(out, r, 64);
}
void mat_transpose(float *out, const float *m)
{
    float r[16];
    for (int c = 0; c < 4; c++) for (int w = 0; w < 4; w++) r[c * 4 + w] = m[w * 4 + c];
    memcpy(out, r, 64);
}
int mat_invert(float *out, const float *m)
{
    extern float sw_mat_inverse(const float *m, float *out, int n);
    float r[16];
    float det = sw_mat_inverse(m, r, 4);
    if (det == 0) { mat_identity(out); return 0; }
    memcpy(out, r, 64);
    return 1;
}
void mstack_init(mstack *s, int max) { s->stack = malloc(sizeof(mat4) * (size_t)max); s->max = max; s->depth = 0; mat_identity(s->stack[0].m); }

static float *top(void) { C->matrix_gen++; return MTOP(C->cur_stack); }
#define NOBEGIN() do { if (C->in_begin) { pgl_error(GL_INVALID_OPERATION); return; } } while (0)

PGLAPI void glMatrixMode(GLenum mode)
{
    CTX_OR_RETURN(); DL(DL_MATRIXMODE, 1, DI(mode)); NOBEGIN();
    switch (mode) {
    case GL_MODELVIEW: C->cur_stack = &C->modelview; break;
    case GL_PROJECTION: C->cur_stack = &C->projection; break;
    case GL_TEXTURE: C->cur_stack = &C->texmat[C->a.active_unit < MAX_TEX_UNITS ? C->a.active_unit : 0]; break;
    default: pgl_error(GL_INVALID_ENUM); return;
    }
    C->a.matrix_mode = mode;
}
PGLAPI void glLoadIdentity(void) { CTX_OR_RETURN(); DL(DL_LOADIDENTITY, 0, DI(0)); NOBEGIN(); mat_identity(top()); }
PGLAPI void glLoadMatrixf(const GLfloat *m)
{
    CTX_OR_RETURN();
    if (C->dl_cur) { dlarg a[16]; for (int i = 0; i < 16; i++) a[i].f = m[i]; if (dl_rec(DL_LOADMATRIX, 16, a)) return; }
    NOBEGIN(); memcpy(top(), m, 64);
}
PGLAPI void glMultMatrixf(const GLfloat *m)
{
    CTX_OR_RETURN();
    if (C->dl_cur) { dlarg a[16]; for (int i = 0; i < 16; i++) a[i].f = m[i]; if (dl_rec(DL_MULTMATRIX, 16, a)) return; }
    NOBEGIN(); float *t = top(); mat_mul(t, t, m);
}
PGLAPI void glLoadMatrixd(const GLdouble *m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; glLoadMatrixf(f); }
PGLAPI void glMultMatrixd(const GLdouble *m) { float f[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; glMultMatrixf(f); }
PGLAPI void glLoadTransposeMatrixf(const GLfloat *m) { float f[16]; mat_transpose(f, m); glLoadMatrixf(f); }
PGLAPI void glMultTransposeMatrixf(const GLfloat *m) { float f[16]; mat_transpose(f, m); glMultMatrixf(f); }
PGLAPI void glLoadTransposeMatrixd(const GLdouble *m) { float f[16], t[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; mat_transpose(t, f); glLoadMatrixf(t); }
PGLAPI void glMultTransposeMatrixd(const GLdouble *m) { float f[16], t[16]; for (int i = 0; i < 16; i++) f[i] = (float)m[i]; mat_transpose(t, f); glMultMatrixf(t); }
PGLAPI void glPushMatrix(void)
{
    CTX_OR_RETURN(); DL(DL_PUSHMATRIX, 0, DI(0)); NOBEGIN();
    mstack *s = C->cur_stack;
    if (s->depth + 1 >= s->max) { pgl_error(GL_STACK_OVERFLOW); return; }
    s->stack[s->depth + 1] = s->stack[s->depth];
    s->depth++;
}
PGLAPI void glPopMatrix(void)
{
    CTX_OR_RETURN(); DL(DL_POPMATRIX, 0, DI(0)); NOBEGIN();
    mstack *s = C->cur_stack;
    if (!s->depth) { pgl_error(GL_STACK_UNDERFLOW); return; }
    s->depth--; C->matrix_gen++;
}
PGLAPI void glTranslatef(GLfloat x, GLfloat y, GLfloat z) { float m[16]; mat_identity(m); m[12] = x; m[13] = y; m[14] = z; glMultMatrixf(m); }
PGLAPI void glTranslated(GLdouble x, GLdouble y, GLdouble z) { glTranslatef((float)x, (float)y, (float)z); }
PGLAPI void glScalef(GLfloat x, GLfloat y, GLfloat z) { float m[16]; mat_identity(m); m[0] = x; m[5] = y; m[10] = z; glMultMatrixf(m); }
PGLAPI void glScaled(GLdouble x, GLdouble y, GLdouble z) { glScalef((float)x, (float)y, (float)z); }
PGLAPI void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z)
{
    float len = pgl_sqrt(x * x + y * y + z * z);
    if (len == 0) return;
    x /= len; y /= len; z /= len;
    float s, c;
    /* exact for multiples of 90 degrees, like Mesa */
    float am = angle - 360.0f * pgl_floor(angle / 360.0f);
    if (am == 0.0f) { s = 0; c = 1; } else if (am == 90.0f) { s = 1; c = 0; } else if (am == 180.0f) { s = 0; c = -1; } else if (am == 270.0f) { s = -1; c = 0; }
    else pgl_sincos(angle * 0.017453292519943295f, &s, &c);
    float t = 1 - c, m[16];
    m[0] = x * x * t + c; m[4] = x * y * t - z * s; m[8] = x * z * t + y * s; m[12] = 0;
    m[1] = y * x * t + z * s; m[5] = y * y * t + c; m[9] = y * z * t - x * s; m[13] = 0;
    m[2] = z * x * t - y * s; m[6] = z * y * t + x * s; m[10] = z * z * t + c; m[14] = 0;
    m[3] = 0; m[7] = 0; m[11] = 0; m[15] = 1;
    glMultMatrixf(m);
}
PGLAPI void glRotated(GLdouble a, GLdouble x, GLdouble y, GLdouble z) { glRotatef((float)a, (float)x, (float)y, (float)z); }
PGLAPI void glFrustum(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
    CTX_OR_RETURN();
    if (n <= 0 || f <= 0 || l == r || b == t || n == f) { pgl_error(GL_INVALID_VALUE); return; }
    float m[16];
    memset(m, 0, sizeof m);
    m[0] = (float)(2 * n / (r - l)); m[5] = (float)(2 * n / (t - b));
    m[8] = (float)((r + l) / (r - l)); m[9] = (float)((t + b) / (t - b)); m[10] = (float)(-(f + n) / (f - n)); m[11] = -1;
    m[14] = (float)(-2 * f * n / (f - n));
    glMultMatrixf(m);
}
PGLAPI void glOrtho(GLdouble l, GLdouble r, GLdouble b, GLdouble t, GLdouble n, GLdouble f)
{
    CTX_OR_RETURN();
    if (l == r || b == t || n == f) { pgl_error(GL_INVALID_VALUE); return; }
    float m[16];
    mat_identity(m);
    m[0] = (float)(2 / (r - l)); m[5] = (float)(2 / (t - b)); m[10] = (float)(-2 / (f - n));
    m[12] = (float)(-(r + l) / (r - l)); m[13] = (float)(-(t + b) / (t - b)); m[14] = (float)(-(f + n) / (f - n));
    glMultMatrixf(m);
}
