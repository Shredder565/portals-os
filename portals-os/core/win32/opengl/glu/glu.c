/*
 * glu.c - glu32.dll: the part of the OpenGL Utility Library that classic
 * programs use: projection and view matrices, gluProject/gluUnProject,
 * mipmap building, image scaling, quadrics (sphere, cylinder, disk).
 * A client of opengl32.dll like any program. No tessellator, no NURBS.
 */
#include <windows.h>
#include <GL/gl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

void APIENTRY gluOrtho2D(GLdouble l, GLdouble r, GLdouble b, GLdouble t) { glOrtho(l, r, b, t, -1, 1); }
void APIENTRY gluPerspective(GLdouble fovy, GLdouble aspect, GLdouble zn, GLdouble zf)
{
    GLdouble t = zn * tan(fovy * PI / 360.0);
    glFrustum(-t * aspect, t * aspect, -t, t, zn, zf);
}
void APIENTRY gluLookAt(GLdouble ex, GLdouble ey, GLdouble ez, GLdouble cx, GLdouble cy, GLdouble cz, GLdouble ux, GLdouble uy, GLdouble uz)
{
    double f[3] = { cx - ex, cy - ey, cz - ez }, l = sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (l == 0) return;
    f[0] /= l; f[1] /= l; f[2] /= l;
    double s[3] = { f[1] * uz - f[2] * uy, f[2] * ux - f[0] * uz, f[0] * uy - f[1] * ux };
    l = sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    if (l == 0) return;
    s[0] /= l; s[1] /= l; s[2] /= l;
    double u[3] = { s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0] };
    GLdouble m[16] = { s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0, 0, 0, 0, 1 };
    glMultMatrixd(m);
    glTranslated(-ex, -ey, -ez);
}
void APIENTRY gluPickMatrix(GLdouble x, GLdouble y, GLdouble w, GLdouble h, GLint *vp)
{
    if (w <= 0 || h <= 0) return;
    glTranslated((vp[2] - 2 * (x - vp[0])) / w, (vp[3] - 2 * (y - vp[1])) / h, 0);
    glScaled(vp[2] / w, vp[3] / h, 1.0);
}
static void mulv(const GLdouble *m, const double *v, double *o) { for (int i = 0; i < 4; i++) o[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2] + m[12 + i] * v[3]; }
static void mulm(const GLdouble *a, const GLdouble *b, double *o) { for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) o[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3]; }
static int invert(const double *m, double *out)
{
    double a[4][8];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) { a[r][c] = m[c * 4 + r]; a[r][c + 4] = r == c; }
    for (int i = 0; i < 4; i++) {
        int p = i;
        for (int r = i + 1; r < 4; r++) if (fabs(a[r][i]) > fabs(a[p][i])) p = r;
        if (a[p][i] == 0) return 0;
        if (p != i) for (int c = 0; c < 8; c++) { double t = a[i][c]; a[i][c] = a[p][c]; a[p][c] = t; }
        double inv = 1.0 / a[i][i];
        for (int c = 0; c < 8; c++) a[i][c] *= inv;
        for (int r = 0; r < 4; r++) if (r != i) { double f = a[r][i]; for (int c = 0; c < 8; c++) a[r][c] -= f * a[i][c]; }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) out[c * 4 + r] = a[r][c + 4];
    return 1;
}
GLint APIENTRY gluProject(GLdouble x, GLdouble y, GLdouble z, const GLdouble *mv, const GLdouble *pr, const GLint *vp, GLdouble *wx, GLdouble *wy, GLdouble *wz)
{
    double v[4] = { x, y, z, 1 }, e[4], c[4];
    mulv(mv, v, e); mulv(pr, e, c);
    if (c[3] == 0) return GL_FALSE;
    *wx = vp[0] + (c[0] / c[3] * 0.5 + 0.5) * vp[2]; *wy = vp[1] + (c[1] / c[3] * 0.5 + 0.5) * vp[3]; *wz = c[2] / c[3] * 0.5 + 0.5;
    return GL_TRUE;
}
GLint APIENTRY gluUnProject(GLdouble wx, GLdouble wy, GLdouble wz, const GLdouble *mv, const GLdouble *pr, const GLint *vp, GLdouble *x, GLdouble *y, GLdouble *z)
{
    double m[16], inv[16], v[4] = { (wx - vp[0]) / vp[2] * 2 - 1, (wy - vp[1]) / vp[3] * 2 - 1, wz * 2 - 1, 1 }, o[4];
    mulm(pr, mv, m);
    if (!invert(m, inv)) return GL_FALSE;
    mulv(inv, v, o);
    if (o[3] == 0) return GL_FALSE;
    *x = o[0] / o[3]; *y = o[1] / o[3]; *z = o[2] / o[3];
    return GL_TRUE;
}

const GLubyte *APIENTRY gluErrorString(GLenum e)
{
    switch (e) {
    case GL_NO_ERROR: return (const GLubyte *)"no error";
    case GL_INVALID_ENUM: return (const GLubyte *)"invalid enumerant";
    case GL_INVALID_VALUE: return (const GLubyte *)"invalid value";
    case GL_INVALID_OPERATION: return (const GLubyte *)"invalid operation";
    case GL_STACK_OVERFLOW: return (const GLubyte *)"stack overflow";
    case GL_STACK_UNDERFLOW: return (const GLubyte *)"stack underflow";
    case GL_OUT_OF_MEMORY: return (const GLubyte *)"out of memory";
    }
    return (const GLubyte *)"unknown error";
}
const GLubyte *APIENTRY gluGetString(GLenum name) { return (const GLubyte *)(name == 100800 /* GLU_VERSION */ ? "1.3 Portals" : ""); }

/* ---- images: RGBA / RGB / luminance bytes ---- */
static int comps(GLenum f) { return f == GL_RGBA || f == 0x80E1 /* GL_BGRA */ ? 4 : f == GL_RGB || f == 0x80E0 /* GL_BGR */ ? 3 : f == GL_LUMINANCE_ALPHA ? 2 : 1; }
GLint APIENTRY gluScaleImage(GLenum format, GLsizei wi, GLsizei hi, GLenum ti, const void *in, GLsizei wo, GLsizei ho, GLenum to, void *out)
{
    if (ti != GL_UNSIGNED_BYTE || to != GL_UNSIGNED_BYTE || wi <= 0 || hi <= 0 || wo <= 0 || ho <= 0) return 100901;   /* GLU_INVALID_VALUE */
    int n = comps(format);
    const unsigned char *s = in;
    unsigned char *d = out;
    for (int y = 0; y < ho; y++) {
        double fy = ((y + 0.5) * hi / ho) - 0.5;
        int y0 = (int)floor(fy); double ty = fy - y0; int y1 = y0 + 1;
        if (y0 < 0) y0 = 0; if (y1 >= hi) y1 = hi - 1;
        for (int x = 0; x < wo; x++) {
            double fx = ((x + 0.5) * wi / wo) - 0.5;
            int x0 = (int)floor(fx); double tx = fx - x0; int x1 = x0 + 1;
            if (x0 < 0) x0 = 0; if (x1 >= wi) x1 = wi - 1;
            for (int c = 0; c < n; c++) {
                double a = s[(y0 * wi + x0) * n + c] * (1 - tx) + s[(y0 * wi + x1) * n + c] * tx, b = s[(y1 * wi + x0) * n + c] * (1 - tx) + s[(y1 * wi + x1) * n + c] * tx;
                d[(y * wo + x) * n + c] = (unsigned char)(a * (1 - ty) + b * ty + 0.5);
            }
        }
    }
    return 0;
}
GLint APIENTRY gluBuild2DMipmaps(GLenum target, GLint internal, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *data)
{
    if (type != GL_UNSIGNED_BYTE || w <= 0 || h <= 0) return 100901;
    int n = comps(format), pw = 1, ph = 1;
    while (pw < w) pw *= 2;
    while (ph < h) ph *= 2;
    /* tightly packed copy of the source (honouring GL_UNPACK_ALIGNMENT) */
    GLint align = 4;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &align);
    int stride = (w * n + align - 1) / align * align;
    unsigned char *src = malloc((size_t)w * h * n), *cur = malloc((size_t)pw * ph * n);
    for (int y = 0; y < h; y++) memcpy(src + (size_t)y * w * n, (const unsigned char *)data + (size_t)y * stride, (size_t)w * n);
    gluScaleImage(format, w, h, GL_UNSIGNED_BYTE, src, pw, ph, GL_UNSIGNED_BYTE, cur);
    free(src);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (int level = 0;; level++) {
        glTexImage2D(target, level, internal, pw, ph, 0, format, GL_UNSIGNED_BYTE, cur);
        if (pw == 1 && ph == 1) break;
        int nw = pw > 1 ? pw / 2 : 1, nh = ph > 1 ? ph / 2 : 1;
        unsigned char *nx = malloc((size_t)nw * nh * n);
        for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) for (int c = 0; c < n; c++) {
            int x0 = pw > 1 ? 2 * x : 0, x1 = pw > 1 ? 2 * x + 1 : 0, y0 = ph > 1 ? 2 * y : 0, y1 = ph > 1 ? 2 * y + 1 : 0;
            nx[(y * nw + x) * n + c] = (unsigned char)((cur[(y0 * pw + x0) * n + c] + cur[(y0 * pw + x1) * n + c] + cur[(y1 * pw + x0) * n + c] + cur[(y1 * pw + x1) * n + c] + 2) / 4);
        }
        free(cur);
        cur = nx; pw = nw; ph = nh;
    }
    free(cur);
    glPixelStorei(GL_UNPACK_ALIGNMENT, align);
    return 0;
}

/* ---- quadrics ---- */
typedef struct GLUquadric { GLenum normals, style, orient; GLboolean tex; } GLUquadric;
GLUquadric *APIENTRY gluNewQuadric(void) { GLUquadric *q = calloc(1, sizeof *q); if (q) { q->normals = 100000; q->style = 100012; q->orient = 100020; } return q; }
void APIENTRY gluDeleteQuadric(GLUquadric *q) { free(q); }
void APIENTRY gluQuadricNormals(GLUquadric *q, GLenum n) { if (q) q->normals = n; }      /* GLU_SMOOTH 100000, GLU_FLAT 100001, GLU_NONE 100002 */
void APIENTRY gluQuadricTexture(GLUquadric *q, GLboolean t) { if (q) q->tex = t; }
void APIENTRY gluQuadricDrawStyle(GLUquadric *q, GLenum s) { if (q) q->style = s; }      /* GLU_POINT 100010, GLU_LINE 100011, GLU_FILL 100012 */
void APIENTRY gluQuadricOrientation(GLUquadric *q, GLenum o) { if (q) q->orient = o; }   /* GLU_OUTSIDE 100020, GLU_INSIDE 100021 */
void APIENTRY gluQuadricCallback(GLUquadric *q, GLenum which, void (APIENTRY *fn)(void)) { (void)q; (void)which; (void)fn; }
static GLenum prim(const GLUquadric *q) { return q->style == 100010 ? GL_POINTS : q->style == 100011 ? GL_LINE_STRIP : GL_QUAD_STRIP; }

void APIENTRY gluSphere(GLUquadric *q, GLdouble r, GLint slices, GLint stacks)
{
    if (!q || slices < 2 || stacks < 1) return;
    double ns = q->orient == 100021 ? -1.0 : 1.0;
    for (int i = 0; i < stacks; i++) {
        double a0 = PI * i / stacks, a1 = PI * (i + 1) / stacks;
        glBegin(prim(q));
        for (int j = 0; j <= slices; j++) {
            double b = 2 * PI * (q->orient == 100021 ? slices - j : j) / slices;
            double x0 = -sin(b) * sin(a1), y0 = cos(b) * sin(a1), z0 = -cos(a1), x1 = -sin(b) * sin(a0), y1 = cos(b) * sin(a0), z1 = -cos(a0);
            /* stacks run from -z to +z as in the reference implementation */
            if (q->normals != 100002) glNormal3d(x1 * ns, y1 * ns, -z1 * ns);
            if (q->tex) glTexCoord2d((double)j / slices, 1.0 - (double)i / stacks);
            glVertex3d(r * x1, r * y1, -r * z1);
            if (q->normals != 100002) glNormal3d(x0 * ns, y0 * ns, -z0 * ns);
            if (q->tex) glTexCoord2d((double)j / slices, 1.0 - (double)(i + 1) / stacks);
            glVertex3d(r * x0, r * y0, -r * z0);
        }
        glEnd();
    }
}
void APIENTRY gluCylinder(GLUquadric *q, GLdouble base, GLdouble top, GLdouble height, GLint slices, GLint stacks)
{
    if (!q || slices < 2 || stacks < 1) return;
    double ns = q->orient == 100021 ? -1.0 : 1.0, nz = (base - top) / (height != 0 ? height : 1), nl = sqrt(1 + nz * nz);
    for (int i = 0; i < stacks; i++) {
        double z0 = height * i / stacks, z1 = height * (i + 1) / stacks, r0 = base + (top - base) * i / stacks, r1 = base + (top - base) * (i + 1) / stacks;
        glBegin(prim(q));
        for (int j = 0; j <= slices; j++) {
            double b = 2 * PI * (q->orient == 100021 ? slices - j : j) / slices, x = -sin(b), y = cos(b);
            if (q->normals != 100002) glNormal3d(x / nl * ns, y / nl * ns, nz / nl * ns);
            if (q->tex) glTexCoord2d((double)j / slices, (double)(i + 1) / stacks);
            glVertex3d(r1 * x, r1 * y, z1);
            if (q->tex) glTexCoord2d((double)j / slices, (double)i / stacks);
            glVertex3d(r0 * x, r0 * y, z0);
        }
        glEnd();
    }
}
void APIENTRY gluDisk(GLUquadric *q, GLdouble inner, GLdouble outer, GLint slices, GLint loops)
{
    if (!q || slices < 2 || loops < 1 || outer <= 0) return;
    if (q->normals != 100002) glNormal3d(0, 0, q->orient == 100021 ? -1 : 1);
    for (int i = 0; i < loops; i++) {
        double r0 = inner + (outer - inner) * i / loops, r1 = inner + (outer - inner) * (i + 1) / loops;
        glBegin(prim(q));
        for (int j = 0; j <= slices; j++) {
            double b = 2 * PI * (q->orient == 100021 ? slices - j : j) / slices, x = sin(b), y = cos(b);
            if (q->tex) glTexCoord2d(0.5 + x * r1 / outer / 2, 0.5 + y * r1 / outer / 2);
            glVertex2d(r1 * x, r1 * y);
            if (q->tex) glTexCoord2d(0.5 + x * r0 / outer / 2, 0.5 + y * r0 / outer / 2);
            glVertex2d(r0 * x, r0 * y);
        }
        glEnd();
    }
}
