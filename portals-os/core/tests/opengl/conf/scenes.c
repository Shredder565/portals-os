/*
 * scenes.c - conformance scenes. The same file is built twice: against
 * Portals GL (host.c + win32/opengl/src) and against Mesa llvmpipe (ref.c,
 * EGL surfaceless). Each scene renders into a 256x256 window; main() reads
 * the pixels back and writes OUTDIR/NAME.ppm. compare.py checks the pairs.
 *
 *   scenes OUTDIR [NAME...]        (no names: all)
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int harness_init(int w, int h, int core);
void harness_done(void);
void harness_stats(void);
int harness_jit_check(void);

#define W 256
#define H 256
static int failures;

/* ---- helpers ---- */
static unsigned rnd_state;
static float frand(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return (float)(rnd_state >> 8) / 16777216.0f; }

static void perspective(float fovy, float aspect, float zn, float zf)
{
    float t = zn * tanf(fovy * 3.14159265f / 360.0f);
    glFrustum(-t * aspect, t * aspect, -t, t, zn, zf);
}
static void ortho2d(void) { glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, W, 0, H, -1, 1); glMatrixMode(GL_MODELVIEW); glLoadIdentity(); }

static GLuint checker_tex(int size, int cell, int mipmaps, GLenum fmt)
{
    unsigned char *p = malloc((size_t)size * size * 4);
    for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
        int on = ((x / cell) ^ (y / cell)) & 1;
        unsigned char *q = p + (y * size + x) * 4;
        q[0] = on ? 255 : 30; q[1] = on ? (unsigned char)(x * 255 / size) : 60; q[2] = on ? 40 : (unsigned char)(y * 255 / size); q[3] = on ? 255 : 96;
    }
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (mipmaps) {
        int lv = 0, s = size;
        unsigned char *cur = p;
        for (;;) {
            glTexImage2D(GL_TEXTURE_2D, lv, (GLint)fmt, s, s, 0, GL_RGBA, GL_UNSIGNED_BYTE, cur);
            if (s == 1) break;
            int ns = s / 2;
            unsigned char *n = malloc((size_t)ns * ns * 4);
            for (int y = 0; y < ns; y++) for (int x = 0; x < ns; x++) for (int c = 0; c < 4; c++)
                n[(y * ns + x) * 4 + c] = (unsigned char)((cur[((2 * y) * s + 2 * x) * 4 + c] + cur[((2 * y) * s + 2 * x + 1) * 4 + c] + cur[((2 * y + 1) * s + 2 * x) * 4 + c] + cur[((2 * y + 1) * s + 2 * x + 1) * 4 + c] + 2) / 4);
            if (cur != p) free(cur);
            cur = n; s = ns; lv++;
        }
        if (cur != p) free(cur);
    } else glTexImage2D(GL_TEXTURE_2D, 0, (GLint)fmt, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, p);
    free(p);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}

static GLuint program(const char *vs, const char *fs)
{
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    GLint ok;
    char log[2048];
    glShaderSource(v, 1, &vs, NULL); glCompileShader(v);
    glGetShaderiv(v, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(v, sizeof log, NULL, log); fprintf(stderr, "vertex shader: %s\n", log); failures++; }
    glShaderSource(f, 1, &fs, NULL); glCompileShader(f);
    glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(f, sizeof log, NULL, log); fprintf(stderr, "fragment shader: %s\n", log); failures++; }
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { glGetProgramInfoLog(p, sizeof log, NULL, log); fprintf(stderr, "link: %s\n", log); failures++; }
    return p;
}

static void sphere(float r, int slices, int stacks)
{
    for (int i = 0; i < stacks; i++) {
        float a0 = 3.14159265f * (float)i / (float)stacks, a1 = 3.14159265f * (float)(i + 1) / (float)stacks;
        glBegin(GL_QUAD_STRIP);
        for (int j = 0; j <= slices; j++) {
            float b = 2 * 3.14159265f * (float)j / (float)slices;
            float x0 = sinf(a0) * cosf(b), y0 = cosf(a0), z0 = sinf(a0) * sinf(b);
            float x1 = sinf(a1) * cosf(b), y1 = cosf(a1), z1 = sinf(a1) * sinf(b);
            glNormal3f(x0, y0, z0); glTexCoord2f((float)j / (float)slices, (float)i / (float)stacks); glVertex3f(r * x0, r * y0, r * z0);
            glNormal3f(x1, y1, z1); glTexCoord2f((float)j / (float)slices, (float)(i + 1) / (float)stacks); glVertex3f(r * x1, r * y1, r * z1);
        }
        glEnd();
    }
}

/* ---- scenes ---- */

/* A mesh of triangles with random vertices that all share edges, drawn additively: any pixel hit twice or missed shows. */
static void s_fill_mesh(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE);
    enum { N = 12 };
    static float px[N + 1][N + 1], py[N + 1][N + 1];
    rnd_state = 7;
    for (int j = 0; j <= N; j++) for (int i = 0; i <= N; i++) {
        px[j][i] = 8.0f + (float)i * 240.0f / N + ((i == 0 || i == N) ? 0 : (frand() - 0.5f) * 14.0f);
        py[j][i] = 8.0f + (float)j * 240.0f / N + ((j == 0 || j == N) ? 0 : (frand() - 0.5f) * 14.0f);
    }
    glColor3f(0.4f, 0.3f, 0.2f);
    glBegin(GL_TRIANGLES);
    for (int j = 0; j < N; j++) for (int i = 0; i < N; i++) {
        glVertex2f(px[j][i], py[j][i]); glVertex2f(px[j][i + 1], py[j][i + 1]); glVertex2f(px[j + 1][i + 1], py[j + 1][i + 1]);
        glVertex2f(px[j][i], py[j][i]); glVertex2f(px[j + 1][i + 1], py[j + 1][i + 1]); glVertex2f(px[j + 1][i], py[j + 1][i]);
    }
    glEnd();
}

/* Edges exactly on pixel centres and pixel boundaries, both windings, thin slivers. */
static void s_fill_edges(void)
{
    ortho2d();
    glClearColor(0, 0, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(1, 1, 1);
    glBegin(GL_TRIANGLES);
    /* axis-aligned right triangles with vertices on pixel centres */
    for (int k = 0; k < 6; k++) {
        float x = 10.5f + (float)k * 40.0f, y = 10.5f;
        glColor3f(1, (float)k / 6.0f, 0.2f);
        glVertex2f(x, y); glVertex2f(x + 30, y); glVertex2f(x, y + 30);
        glColor3f(0.2f, 1, (float)k / 6.0f);
        glVertex2f(x + 30, y + 30.0f); glVertex2f(x, y + 30); glVertex2f(x + 30, y);      /* shares the diagonal */
    }
    /* vertices on integer coordinates (pixel corners) */
    for (int k = 0; k < 6; k++) {
        float x = 10.0f + (float)k * 40.0f, y = 60.0f;
        glColor3f(0.9f, 0.9f, (float)k / 6.0f);
        glVertex2f(x, y); glVertex2f(x + 30, y); glVertex2f(x + 15, y + 25 + (float)k);
    }
    /* clockwise */
    for (int k = 0; k < 6; k++) {
        float x = 10.25f + (float)k * 40.0f, y = 100.75f;
        glColor3f(0.3f, 0.6f, 1);
        glVertex2f(x, y); glVertex2f(x + 12 + (float)k * 2, y + 30); glVertex2f(x + 30, y + (float)k);
    }
    /* slivers */
    for (int k = 0; k < 20; k++) {
        float x = 12.0f + (float)k * 12.0f;
        glColor3f(1, 1, 0.5f);
        glVertex2f(x, 150.3f); glVertex2f(x + 0.6f + (float)k * 0.1f, 150.3f); glVertex2f(x + 5.0f, 200.7f);
    }
    /* a fan around a centre on a pixel centre */
    glEnd();
    glBegin(GL_TRIANGLE_FAN);
    glColor3f(1, 0, 1); glVertex2f(128.5f, 228.5f);
    for (int k = 0; k <= 16; k++) { float a = (float)k * 6.2831853f / 16.0f; glColor3f((float)(k & 1), 0.5f, 1); glVertex2f(128.5f + 100.0f * cosf(a), 228.5f + 22.0f * sinf(a)); }
    glEnd();
}

static void s_depth(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(50, 1, 1, 20);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0, 0, -6);
    glClearColor(0.1f, 0.1f, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    /* three interpenetrating quads */
    for (int k = 0; k < 3; k++) {
        glPushMatrix();
        glRotatef(60.0f * (float)k + 15, 0.3f, 1, 0.2f);
        glBegin(GL_QUADS);
        glColor3f(k == 0, k == 1, k == 2); glVertex3f(-2, -1.5f, 0);
        glColor3f(1, k == 1, k == 2); glVertex3f(2, -1.5f, 0);
        glColor3f(k == 0, 1, k == 2); glVertex3f(2, 1.5f, 0);
        glColor3f(k == 0, k == 1, 1); glVertex3f(-2, 1.5f, 0);
        glEnd();
        glPopMatrix();
    }
    /* depth functions over what is there */
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    static const GLenum funcs[] = { GL_GREATER, GL_EQUAL, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS, GL_NEVER };
    glDepthMask(GL_FALSE);
    for (int k = 0; k < 6; k++) {
        glDepthFunc(funcs[k]);
        float x = -0.95f + (float)k * 0.32f;
        glColor3f(1, 1, 1);
        glBegin(GL_QUADS); glVertex3f(x, -0.95f, 0.955f); glVertex3f(x + 0.25f, -0.95f, 0.955f); glVertex3f(x + 0.25f, -0.7f, 0.98f); glVertex3f(x, -0.7f, 0.98f); glEnd();
    }
}

static void s_stencil(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 1); glClearStencil(0); glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_STENCIL_TEST);
    glColorMask(0, 0, 0, 0);
    glStencilFunc(GL_ALWAYS, 1, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
    /* overlapping circles count up */
    for (int k = 0; k < 5; k++) {
        glBegin(GL_TRIANGLE_FAN);
        float cx = 70.0f + (float)k * 28.0f, cy = 128.0f + 30.0f * sinf((float)k);
        glVertex2f(cx, cy);
        for (int i = 0; i <= 40; i++) glVertex2f(cx + 60 * cosf((float)i * 0.15707963f), cy + 60 * sinf((float)i * 0.15707963f));
        glEnd();
    }
    glColorMask(1, 1, 1, 1);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    static const float col[6][3] = { { 0.2f, 0.2f, 0.2f }, { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 1, 0 }, { 1, 0, 1 } };
    for (int k = 0; k < 6; k++) {
        glStencilFunc(GL_EQUAL, k, 0xFF);
        glColor3fv(col[k]);
        glBegin(GL_QUADS); glVertex2f(0, 0); glVertex2f(W, 0); glVertex2f(W, H); glVertex2f(0, H); glEnd();
    }
    /* masks, replace, invert, wrap */
    glStencilFunc(GL_ALWAYS, 0x5A, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); glStencilMask(0x0F);
    glColorMask(0, 0, 0, 0);
    glBegin(GL_QUADS); glVertex2f(10, 10); glVertex2f(120, 10); glVertex2f(120, 40); glVertex2f(10, 40); glEnd();
    glStencilMask(0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT);
    glBegin(GL_QUADS); glVertex2f(60, 5); glVertex2f(200, 5); glVertex2f(200, 30); glVertex2f(60, 30); glEnd();
    glColorMask(1, 1, 1, 1);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glStencilFunc(GL_EQUAL, 0x0A, 0x0F); glColor3f(1, 1, 1);
    glBegin(GL_QUADS); glVertex2f(0, 0); glVertex2f(W, 0); glVertex2f(W, 50); glVertex2f(0, 50); glEnd();
    glStencilFunc(GL_LESS, 0x80, 0xFF); glColor3f(0, 1, 1);
    glBegin(GL_QUADS); glVertex2f(0, 0); glVertex2f(W, 0); glVertex2f(W, 50); glVertex2f(0, 50); glEnd();
}

static void s_blend(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_QUADS);
    glColor4f(0.9f, 0.1f, 0.1f, 0.2f); glVertex2f(0, 0); glColor4f(0.1f, 0.9f, 0.1f, 0.9f); glVertex2f(W, 0);
    glColor4f(0.1f, 0.1f, 0.9f, 0.6f); glVertex2f(W, H); glColor4f(0.9f, 0.9f, 0.1f, 0.4f); glVertex2f(0, H);
    glEnd();
    static const GLenum fac[] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                  GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE };
    static const GLenum eq[] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };
    glEnable(GL_BLEND);
    glBlendColor(0.3f, 0.6f, 0.8f, 0.5f);
    int n = 0;
    for (int j = 0; j < 8; j++) for (int i = 0; i < 8; i++, n++) {
        GLenum s = fac[n % 13], d = fac[(n * 5 + 3) % 12];
        glBlendFunc(s, d);
        glBlendEquation(eq[(n / 13) % 5]);
        float x = (float)i * 32 + 3, y = (float)j * 32 + 3;
        glBegin(GL_QUADS);
        glColor4f(0.8f, 0.5f, 0.2f, 0.7f); glVertex2f(x, y);
        glColor4f(0.2f, 0.8f, 0.5f, 0.3f); glVertex2f(x + 26, y);
        glColor4f(0.5f, 0.2f, 0.8f, 1.0f); glVertex2f(x + 26, y + 26);
        glColor4f(1.0f, 1.0f, 1.0f, 0.0f); glVertex2f(x, y + 26);
        glEnd();
    }
}

static void s_tex_filter(void)
{
    ortho2d();
    glClearColor(0.2f, 0.2f, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT);
    GLuint t = checker_tex(8, 1, 0, GL_RGBA);
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    static const GLenum wraps[] = { GL_REPEAT, GL_CLAMP_TO_EDGE, GL_MIRRORED_REPEAT, GL_CLAMP_TO_BORDER };
    float border[4] = { 1, 0, 1, 1 };
    glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
    for (int j = 0; j < 2; j++) for (int i = 0; i < 4; i++) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, j ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, j ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)wraps[i]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)wraps[i]);
        float x = (float)i * 64 + 2, y = (float)j * 128 + 2;
        glBegin(GL_QUADS);
        glTexCoord2f(-0.6f, -0.4f); glVertex2f(x, y); glTexCoord2f(1.7f, -0.4f); glVertex2f(x + 60, y);
        glTexCoord2f(1.7f, 1.9f); glVertex2f(x + 60, y + 124); glTexCoord2f(-0.6f, 1.9f); glVertex2f(x, y + 124);
        glEnd();
    }
    glDeleteTextures(1, &t);
}

static void s_tex_mipmap(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(60, 1, 0.1f, 100);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glClearColor(0.3f, 0.5f, 0.8f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    GLuint t = checker_tex(64, 8, 1, GL_RGB);
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    static const GLenum minf[] = { GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR };
    for (int k = 0; k < 4; k++) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (GLint)minf[k]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        float x0 = -2.0f + (float)k, x1 = x0 + 0.95f;
        glColor3f(1, 1, 1);
        glBegin(GL_QUADS);
        glTexCoord2f(0, 0); glVertex3f(x0, -1, -1.2f); glTexCoord2f(2, 0); glVertex3f(x1, -1, -1.2f);
        glTexCoord2f(2, 30); glVertex3f(x1, -1, -40); glTexCoord2f(0, 30); glVertex3f(x0, -1, -40);
        glEnd();
    }
    /* a wall facing the viewer at a minified scale, generated mipmaps */
    GLuint t2;
    glGenTextures(1, &t2); glBindTexture(GL_TEXTURE_2D, t2);
    unsigned char img[32 * 32 * 3];
    for (int i = 0; i < 32 * 32; i++) { img[i * 3] = (unsigned char)((i % 32) * 8); img[i * 3 + 1] = (unsigned char)((i / 32) * 8); img[i * 3 + 2] = (unsigned char)(((i % 32) ^ (i / 32)) & 4 ? 255 : 0); }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 32, 32, 0, GL_RGB, GL_UNSIGNED_BYTE, img);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex3f(-1.5f, 0.2f, -3); glTexCoord2f(6, 0); glVertex3f(1.5f, 0.2f, -3);
    glTexCoord2f(6, 3); glVertex3f(1.5f, 1.4f, -3); glTexCoord2f(0, 3); glVertex3f(-1.5f, 1.4f, -3);
    glEnd();
    GLuint ts[2] = { t, t2 };
    glDeleteTextures(2, ts);
}

static void s_lighting(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(45, 1, 1, 30);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0, 0, -8);
    glClearColor(0.05f, 0.05f, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glEnable(GL_LIGHTING); glEnable(GL_NORMALIZE);
    float amb[] = { 0.1f, 0.1f, 0.15f, 1 };
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    float d0[] = { 0.9f, 0.8f, 0.7f, 1 }, p0[] = { 1, 1, 1, 0 }, s0[] = { 1, 1, 1, 1 };
    glEnable(GL_LIGHT0); glLightfv(GL_LIGHT0, GL_DIFFUSE, d0); glLightfv(GL_LIGHT0, GL_POSITION, p0); glLightfv(GL_LIGHT0, GL_SPECULAR, s0);
    float d1[] = { 0.2f, 0.4f, 1.0f, 1 }, p1[] = { -3, -1, 2, 1 };
    glEnable(GL_LIGHT1); glLightfv(GL_LIGHT1, GL_DIFFUSE, d1); glLightfv(GL_LIGHT1, GL_POSITION, p1);
    glLightf(GL_LIGHT1, GL_LINEAR_ATTENUATION, 0.1f); glLightf(GL_LIGHT1, GL_QUADRATIC_ATTENUATION, 0.02f);
    float d2[] = { 1, 0.2f, 0.2f, 1 }, p2[] = { 0, 3, 4, 1 }, sd[] = { 0, -0.6f, -1 };
    glEnable(GL_LIGHT2); glLightfv(GL_LIGHT2, GL_DIFFUSE, d2); glLightfv(GL_LIGHT2, GL_POSITION, p2); glLightfv(GL_LIGHT2, GL_SPOT_DIRECTION, sd);
    glLightf(GL_LIGHT2, GL_SPOT_CUTOFF, 25); glLightf(GL_LIGHT2, GL_SPOT_EXPONENT, 8);
    float ms[] = { 0.9f, 0.9f, 0.9f, 1 }, md[] = { 0.6f, 0.6f, 0.6f, 1 }, me[] = { 0.05f, 0, 0, 1 };
    glMaterialfv(GL_FRONT, GL_SPECULAR, ms); glMaterialf(GL_FRONT, GL_SHININESS, 40); glMaterialfv(GL_FRONT, GL_DIFFUSE, md); glMaterialfv(GL_FRONT, GL_EMISSION, me);
    glPushMatrix(); glTranslatef(-1.6f, 0.8f, 0); sphere(1.3f, 32, 24); glPopMatrix();
    /* colour material, flat shading */
    glEnable(GL_COLOR_MATERIAL); glColorMaterial(GL_FRONT, GL_AMBIENT_AND_DIFFUSE); glShadeModel(GL_FLAT);
    glColor3f(0.2f, 0.9f, 0.3f);
    glPushMatrix(); glTranslatef(1.7f, 0.9f, 0); glRotatef(30, 1, 0, 0); sphere(1.2f, 12, 8); glPopMatrix();
    glShadeModel(GL_SMOOTH); glDisable(GL_COLOR_MATERIAL);
    /* two-sided, local viewer, a floor */
    glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, 1); glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
    float bd[] = { 0.9f, 0.1f, 0.9f, 1 };
    glMaterialfv(GL_BACK, GL_DIFFUSE, bd);
    /* triangles: how a quad is split is up to the implementation, and with two-sided lighting Mesa takes another path */
    glBegin(GL_TRIANGLES);
    for (int i = 0; i < 8; i++) for (int j = 0; j < 4; j++) {
        float x = -4.0f + (float)i, z = -2.0f + (float)j;
        glNormal3f(0, (i & 1) ? 1.0f : -1.0f, 0);          /* alternately facing: front and back materials */
        if (i & 1) { glVertex3f(x, -2, z); glVertex3f(x, -2, z + 1); glVertex3f(x + 1, -2, z + 1); glVertex3f(x, -2, z); glVertex3f(x + 1, -2, z + 1); glVertex3f(x + 1, -2, z); }
        else { glVertex3f(x, -2, z); glVertex3f(x + 1, -2, z); glVertex3f(x + 1, -2, z + 1); glVertex3f(x, -2, z); glVertex3f(x + 1, -2, z + 1); glVertex3f(x, -2, z + 1); }
    }
    glEnd();
}

static void s_fog(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(60, 1, 0.5f, 60);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    float fc[] = { 0.7f, 0.7f, 0.8f, 1 };
    glClearColor(fc[0], fc[1], fc[2], 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_FOG); glFogfv(GL_FOG_COLOR, fc);
    static const GLenum modes[] = { GL_LINEAR, GL_EXP, GL_EXP2 };
    for (int k = 0; k < 3; k++) {
        glFogi(GL_FOG_MODE, (GLint)modes[k]); glFogf(GL_FOG_START, 2); glFogf(GL_FOG_END, 30); glFogf(GL_FOG_DENSITY, 0.06f);
        float x0 = -3.0f + (float)k * 2, x1 = x0 + 1.9f;
        glBegin(GL_QUADS);
        for (int i = 0; i < 20; i++) {
            float z0 = -1.0f - (float)i * 2, z1 = z0 - 2;
            glColor3f((i & 1) ? 0.9f : 0.1f, 0.2f, (i & 1) ? 0.1f : 0.8f);
            glVertex3f(x0, -1, z0); glVertex3f(x1, -1, z0); glVertex3f(x1, -1, z1); glVertex3f(x0, -1, z1);
        }
        glEnd();
    }
}

static void s_texenv(void)
{
    ortho2d();
    glClearColor(0.3f, 0.3f, 0.3f, 1); glClear(GL_COLOR_BUFFER_BIT);
    static const GLenum fmts[] = { GL_RGBA, GL_RGB, GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA, GL_INTENSITY };
    static const GLenum envs[] = { GL_MODULATE, GL_REPLACE, GL_DECAL, GL_BLEND, GL_ADD };
    glEnable(GL_TEXTURE_2D);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    float ec[] = { 0.2f, 0.9f, 0.4f, 0.7f };
    for (int j = 0; j < 6; j++) {
        GLuint t = checker_tex(8, 2, 0, fmts[j]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        for (int i = 0; i < 5; i++) {
            if (envs[i] == GL_DECAL && j >= 2) continue;       /* undefined for these formats */
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, (GLint)envs[i]);
            glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, ec);
            float x = (float)i * 51 + 2, y = (float)j * 42 + 2;
            glBegin(GL_QUADS);
            glColor4f(1, 0.6f, 0.3f, 0.9f); glTexCoord2f(0, 0); glVertex2f(x, y);
            glColor4f(0.3f, 1, 0.6f, 0.8f); glTexCoord2f(1, 0); glVertex2f(x + 47, y);
            glColor4f(0.6f, 0.3f, 1, 1.0f); glTexCoord2f(1, 1); glVertex2f(x + 47, y + 38);
            glColor4f(1, 1, 1, 0.5f); glTexCoord2f(0, 1); glVertex2f(x, y + 38);
            glEnd();
        }
        glDeleteTextures(1, &t);
    }
}

static void s_multitex(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    GLuint t0 = checker_tex(16, 4, 0, GL_RGB);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glActiveTexture(GL_TEXTURE1);
    GLuint t1 = checker_tex(4, 1, 0, GL_RGBA);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    static const GLenum comb[] = { GL_MODULATE, GL_ADD, GL_ADD_SIGNED, GL_INTERPOLATE, GL_SUBTRACT, GL_REPLACE };
    for (int k = 0; k < 6; k++) {
        glActiveTexture(GL_TEXTURE0); glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glActiveTexture(GL_TEXTURE1); glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, (GLint)comb[k]); glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
        glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_PREVIOUS); glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_TEXTURE); glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_PRIMARY_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_ALPHA); glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, GL_PRIMARY_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_RGB_SCALE, k == 0 ? 2 : 1);
        float x = (float)(k % 3) * 85 + 3, y = (float)(k / 3) * 127 + 3;
        glBegin(GL_QUADS);
        glColor4f(1, 1, 1, 0.1f); glMultiTexCoord2f(GL_TEXTURE0, 0, 0); glMultiTexCoord2f(GL_TEXTURE1, 0, 0); glVertex2f(x, y);
        glColor4f(1, 0.8f, 0.8f, 0.9f); glMultiTexCoord2f(GL_TEXTURE0, 1, 0); glMultiTexCoord2f(GL_TEXTURE1, 2, 0); glVertex2f(x + 79, y);
        glColor4f(0.8f, 1, 0.8f, 0.9f); glMultiTexCoord2f(GL_TEXTURE0, 1, 1); glMultiTexCoord2f(GL_TEXTURE1, 2, 3); glVertex2f(x + 79, y + 121);
        glColor4f(0.8f, 0.8f, 1, 0.1f); glMultiTexCoord2f(GL_TEXTURE0, 0, 1); glMultiTexCoord2f(GL_TEXTURE1, 0, 3); glVertex2f(x, y + 121);
        glEnd();
    }
    GLuint ts[2] = { t0, t1 };
    glDeleteTextures(2, ts);
    glActiveTexture(GL_TEXTURE0);
}

static void s_arrays(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(40, 1, 1, 20);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0, 0, -7); glRotatef(25, 1, 0, 0); glRotatef(-35, 0, 1, 0);
    glClearColor(0.15f, 0.15f, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
    static const float v[8][3] = { { -1, -1, -1 }, { 1, -1, -1 }, { 1, 1, -1 }, { -1, 1, -1 }, { -1, -1, 1 }, { 1, -1, 1 }, { 1, 1, 1 }, { -1, 1, 1 } };
    static const unsigned char c[8][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 0, 255 }, { 0, 255, 255, 255 }, { 255, 0, 255, 255 }, { 255, 255, 255, 255 }, { 40, 40, 40, 255 } };
    static const unsigned short idx[36] = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2, 1, 2, 6, 1, 6, 5, 0, 4, 7, 0, 7, 3 };
    glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_COLOR_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, v); glColorPointer(4, GL_UNSIGNED_BYTE, 0, c);
    glPushMatrix(); glTranslatef(-1.3f, 0, 0); glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, idx); glPopMatrix();
    /* the same from buffer objects, flat shaded */
    GLuint b[3];
    glGenBuffers(3, b);
    glBindBuffer(GL_ARRAY_BUFFER, b[0]); glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW); glVertexPointer(3, GL_FLOAT, 0, (void *)0);
    glBindBuffer(GL_ARRAY_BUFFER, b[1]); glBufferData(GL_ARRAY_BUFFER, sizeof c, c, GL_STATIC_DRAW); glColorPointer(4, GL_UNSIGNED_BYTE, 0, (void *)0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b[2]); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof idx, idx, GL_STATIC_DRAW);
    glShadeModel(GL_FLAT);
    glPushMatrix(); glTranslatef(1.5f, 0.2f, 0); glRotatef(20, 0, 0, 1); glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, (void *)0); glPopMatrix();
    glShadeModel(GL_SMOOTH);
    glBindBuffer(GL_ARRAY_BUFFER, 0); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDisableClientState(GL_VERTEX_ARRAY); glDisableClientState(GL_COLOR_ARRAY);
    glDeleteBuffers(3, b);
    /* a display list with strips, fans, polygons, called three times */
    glDisable(GL_CULL_FACE);
    GLuint l = glGenLists(1);
    glNewList(l, GL_COMPILE);
    glBegin(GL_TRIANGLE_STRIP);
    for (int i = 0; i < 10; i++) { glColor3f((float)i / 9.0f, 1 - (float)i / 9.0f, 0.5f); glVertex3f(-1 + (float)i * 0.22f, (i & 1) ? 0.3f : 0, 0); }
    glEnd();
    glBegin(GL_POLYGON);
    for (int i = 0; i < 7; i++) { glColor3f(0.5f, (float)i / 6.0f, 1); glVertex3f(0.4f * cosf((float)i * 0.8976f), -0.5f + 0.4f * sinf((float)i * 0.8976f), 0); }
    glEnd();
    glEndList();
    for (int k = 0; k < 3; k++) { glPushMatrix(); glTranslatef(-1.5f + (float)k * 1.5f, -2.2f, 1.5f); glRotatef((float)k * 30, 0, 1, 0); glCallList(l); glPopMatrix(); }
    glDeleteLists(l, 1);
}

static void s_misc(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    /* scissor */
    glEnable(GL_SCISSOR_TEST); glScissor(20, 20, 60, 40);
    glClearColor(0.5f, 0.2f, 0.2f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(0, 1, 0); glBegin(GL_TRIANGLES); glVertex2f(0, 0); glVertex2f(120, 30); glVertex2f(30, 120); glEnd();
    glDisable(GL_SCISSOR_TEST);
    /* colour mask */
    glColorMask(1, 0, 1, 1); glColor3f(1, 1, 1); glBegin(GL_QUADS); glVertex2f(100, 10); glVertex2f(160, 10); glVertex2f(160, 60); glVertex2f(100, 60); glEnd();
    glColorMask(1, 1, 1, 1);
    /* alpha test */
    glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f);
    glBegin(GL_QUADS); glColor4f(1, 1, 0, 0); glVertex2f(170, 10); glColor4f(1, 1, 0, 1); glVertex2f(250, 10); glColor4f(0, 1, 1, 1); glVertex2f(250, 60); glColor4f(0, 1, 1, 0); glVertex2f(170, 60); glEnd();
    glDisable(GL_ALPHA_TEST);
    /* culling: of each pair only one winding shows */
    glEnable(GL_CULL_FACE);
    for (int k = 0; k < 4; k++) {
        glCullFace(k & 1 ? GL_FRONT : GL_BACK); glFrontFace(k & 2 ? GL_CW : GL_CCW);
        float x = 10 + (float)k * 60, y = 80;
        glColor3f(1, 0.5f, 0); glBegin(GL_TRIANGLES); glVertex2f(x, y); glVertex2f(x + 25, y); glVertex2f(x, y + 40); glEnd();
        glColor3f(0, 0.5f, 1); glBegin(GL_TRIANGLES); glVertex2f(x + 28, y); glVertex2f(x + 28, y + 40); glVertex2f(x + 53, y); glEnd();
    }
    glDisable(GL_CULL_FACE); glFrontFace(GL_CCW); glCullFace(GL_BACK);
    /* polygon offset: coplanar quads, the offset one wins */
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
    glColor3f(1, 0, 0); glBegin(GL_QUADS); glVertex3f(10, 140, 0); glVertex3f(120, 140, 0.3f); glVertex3f(120, 200, 0.3f); glVertex3f(10, 200, 0); glEnd();
    glDepthFunc(GL_LESS);
    glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-1, -2);
    glColor3f(0, 1, 0); glBegin(GL_QUADS); glVertex3f(40, 150, 0.0818181f); glVertex3f(90, 150, 0.2181818f); glVertex3f(90, 190, 0.2181818f); glVertex3f(40, 190, 0.0818181f); glEnd();
    glDisable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1, 2); glEnable(GL_POLYGON_OFFSET_FILL);
    glColor3f(0, 0, 1); glBegin(GL_QUADS); glVertex3f(60, 160, 0.1363636f); glVertex3f(110, 160, 0.2727272f); glVertex3f(110, 198, 0.2727272f); glVertex3f(60, 198, 0.1363636f); glEnd();
    glDisable(GL_POLYGON_OFFSET_FILL); glDisable(GL_DEPTH_TEST);
    /* quads and a quad strip with per-vertex colours */
    glBegin(GL_QUAD_STRIP);
    for (int i = 0; i < 6; i++) { glColor3f((float)i / 5.0f, 0.3f, 1 - (float)i / 5.0f); glVertex2f(140 + (float)i * 20, 140); glColor3f(1, (float)i / 5.0f, 0.3f); glVertex2f(145 + (float)i * 20, 200 - (float)i * 4); }
    glEnd();
    /* glReadPixels -> glDrawPixels, glCopyTexImage2D */
    unsigned char buf[40 * 30 * 4];
    glReadPixels(20, 20, 40, 30, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    glRasterPos2i(10, 215); glDrawPixels(40, 30, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 100, 80, 64, 64, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBegin(GL_QUADS); glTexCoord2f(0, 0); glVertex2f(70, 212); glTexCoord2f(1, 0); glVertex2f(250, 212); glTexCoord2f(1, 1); glVertex2f(250, 250); glTexCoord2f(0, 1); glVertex2f(70, 250); glEnd();
    glDisable(GL_TEXTURE_2D);
    glDeleteTextures(1, &t);
}

static void s_lines_points(void)
{
    ortho2d();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glColor3f(1, 1, 1);
    glBegin(GL_LINES);
    for (int i = 0; i < 16; i++) { float a = (float)i * 0.3926991f; glColor3f((float)(i & 1), 1, (float)(i & 2) / 2); glVertex2f(128.5f, 128.5f); glVertex2f(128.5f + 100 * cosf(a), 128.5f + 100 * sinf(a)); }
    glEnd();
    glLineWidth(3);
    glBegin(GL_LINE_LOOP); glColor3f(1, 0, 0); glVertex2f(20.5f, 20.5f); glVertex2f(235.5f, 20.5f); glVertex2f(235.5f, 235.5f); glVertex2f(20.5f, 235.5f); glEnd();
    glLineWidth(1);
    for (int s = 1; s <= 6; s++) {
        glPointSize((float)s * 2 - 1);
        glBegin(GL_POINTS);
        for (int i = 0; i < 6; i++) { glColor3f(1, (float)i / 5, (float)s / 6); glVertex2f(40.5f + (float)i * 30, 30.5f + (float)s * 30); }
        glEnd();
    }
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glColor3f(0, 1, 0); glBegin(GL_TRIANGLES); glVertex2f(150.5f, 150.5f); glVertex2f(230.5f, 160.5f); glVertex2f(180.5f, 220.5f); glEnd();
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
}

static const char *vs120 =
    "#version 120\n"
    "attribute vec3 aPos;\n"
    "uniform mat4 mvp; uniform float time;\n"
    "varying vec2 uv; varying vec3 col;\n"
    "vec3 hue(float h) { return clamp(abs(fract(h + vec3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0, 0.0, 1.0); }\n"
    "void main() {\n"
    "  gl_Position = mvp * vec4(aPos, 1.0);\n"
    "  uv = aPos.xy * 0.5 + 0.5;\n"
    "  col = hue(uv.x * 0.7 + time);\n"
    "}\n";
static const char *fs120 =
    "#version 120\n"
    "uniform sampler2D tex; uniform vec3 lights[3]; uniform int count; uniform float time;\n"
    "varying vec2 uv; varying vec3 col;\n"
    "struct Wave { float freq; float amp; };\n"
    "uniform Wave waves[2];\n"
    "float ripple(vec2 p, Wave w) { return w.amp * sin(length(p) * w.freq); }\n"
    "void main() {\n"
    "  vec2 p = uv * 2.0 - 1.0;\n"
    "  float r = 0.0;\n"
    "  for (int i = 0; i < 2; i++) r += ripple(p - vec2(float(i) * 0.5, 0.2), waves[i]);\n"
    "  vec3 acc = vec3(0.0);\n"
    "  for (int i = 0; i < count; i++) {\n"
    "    vec2 d = p - lights[i].xy;\n"
    "    float a = lights[i].z / (0.05 + dot(d, d));\n"
    "    if (a < 0.08) continue;\n"
    "    if (i == 2 && p.y > 0.6) break;\n"
    "    acc += a * (i == 0 ? vec3(1.0, 0.3, 0.2) : i == 1 ? vec3(0.2, 1.0, 0.3) : vec3(0.3, 0.3, 1.0));\n"
    "  }\n"
    "  vec4 t = texture2D(tex, uv * 3.0 + r * 0.05);\n"
    "  vec3 c = mix(col, t.rgb, 0.5) + acc * 0.25;\n"
    "  float m = mod(floor(uv.x * 8.0) + floor(uv.y * 8.0), 2.0);\n"
    "  if (m > 0.5 && length(p) > 0.9) discard;\n"
    "  c *= smoothstep(1.4, 0.2, length(p));\n"
    "  gl_FragColor = vec4(pow(clamp(c, 0.0, 1.0), vec3(0.8)), 1.0);\n"
    "}\n";

static void s_glsl120(void)
{
    glClearColor(0.1f, 0.1f, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT);
    GLuint p = program(vs120, fs120);
    glUseProgram(p);
    float mvp[16] = { 0.95f, 0, 0, 0, 0, 0.95f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    glUniformMatrix4fv(glGetUniformLocation(p, "mvp"), 1, GL_FALSE, mvp);
    glUniform1f(glGetUniformLocation(p, "time"), 0.37f);
    float lights[9] = { -0.5f, -0.4f, 0.4f, 0.5f, 0.3f, 0.5f, 0.0f, 0.7f, 0.6f };
    glUniform3fv(glGetUniformLocation(p, "lights"), 3, lights);
    glUniform1i(glGetUniformLocation(p, "count"), 3);
    glUniform1f(glGetUniformLocation(p, "waves[0].freq"), 20.0f); glUniform1f(glGetUniformLocation(p, "waves[0].amp"), 1.0f);
    glUniform1f(glGetUniformLocation(p, "waves[1].freq"), 33.0f); glUniform1f(glGetUniformLocation(p, "waves[1].amp"), 0.5f);
    GLuint t = checker_tex(16, 2, 1, GL_RGB);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform1i(glGetUniformLocation(p, "tex"), 0);
    static const float quad[] = { -1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0 };
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0);
    glUseProgram(0); glDeleteProgram(p); glDeleteTextures(1, &t);
}

/* built-in state in GLSL 1.20: per-pixel lighting from gl_LightSource / gl_FrontMaterial, ftransform */
static void s_glsl_builtin(void)
{
    static const char *vs = "varying vec3 n, e;\nvoid main() { gl_Position = ftransform(); n = gl_NormalMatrix * gl_Normal; e = (gl_ModelViewMatrix * gl_Vertex).xyz;\n"
                            " gl_TexCoord[0] = gl_TextureMatrix[0] * gl_MultiTexCoord0; gl_FrontColor = gl_Color; }\n";
    static const char *fs = "varying vec3 n, e;\nuniform sampler2D tex;\nvoid main() {\n vec3 N = normalize(n); vec3 L = normalize(gl_LightSource[0].position.xyz - e);\n"
                            " vec3 R = reflect(-L, N); vec3 V = normalize(-e);\n float d = max(dot(N, L), 0.0); float s = pow(max(dot(R, V), 0.0), gl_FrontMaterial.shininess);\n"
                            " vec4 t = texture2D(tex, gl_TexCoord[0].st);\n"
                            " gl_FragColor = vec4(gl_LightModel.ambient.rgb * t.rgb + d * gl_LightSource[0].diffuse.rgb * t.rgb * gl_Color.rgb + s * gl_FrontMaterial.specular.rgb, 1.0);\n}\n";
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(40, 1, 1, 20);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0, 0, -5);
    glClearColor(0, 0, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    float lp[] = { 2, 3, 4, 1 }, ld[] = { 1, 0.9f, 0.8f, 1 }, ms[] = { 0.8f, 0.8f, 0.8f, 1 };
    glLightfv(GL_LIGHT0, GL_POSITION, lp); glLightfv(GL_LIGHT0, GL_DIFFUSE, ld);
    glMaterialfv(GL_FRONT, GL_SPECULAR, ms); glMaterialf(GL_FRONT, GL_SHININESS, 30);
    GLuint t = checker_tex(32, 4, 1, GL_RGB);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glMatrixMode(GL_TEXTURE); glLoadIdentity(); glScalef(4, 2, 1); glMatrixMode(GL_MODELVIEW);
    GLuint p = program(vs, fs);
    glUseProgram(p);
    glUniform1i(glGetUniformLocation(p, "tex"), 0);
    glColor3f(1, 0.9f, 0.9f);
    glRotatef(30, 1, 0.3f, 0);
    sphere(1.5f, 40, 30);
    glUseProgram(0); glDeleteProgram(p); glDeleteTextures(1, &t);
    glMatrixMode(GL_TEXTURE); glLoadIdentity(); glMatrixMode(GL_MODELVIEW);
}

static const char *vs330 =
    "#version 330 core\n"
    "layout(location = 0) in vec3 aPos;\nlayout(location = 1) in vec3 aNormal;\nlayout(location = 2) in vec2 aUV;\nlayout(location = 3) in vec3 aOffset;\n"
    "uniform mat4 uView; uniform mat4 uProj;\n"
    "out vec3 vN; out vec2 vUV; out vec3 vPos; flat out int vId;\n"
    "void main() {\n"
    "  vec3 wp = aPos * (0.6 + 0.1 * float(gl_InstanceID)) + aOffset;\n"
    "  vPos = wp; vN = aNormal; vUV = aUV; vId = gl_InstanceID;\n"
    "  gl_Position = uProj * uView * vec4(wp, 1.0);\n"
    "}\n";
static const char *fs330 =
    "#version 330 core\n"
    "in vec3 vN; in vec2 vUV; in vec3 vPos; flat in int vId;\n"
    "uniform sampler2D uTex; uniform samplerCube uEnv; uniform vec3 uLight; uniform vec3 uEye;\n"
    "out vec4 FragColor;\n"
    "const vec3 tint[4] = vec3[4](vec3(1.0, 0.8, 0.8), vec3(0.8, 1.0, 0.8), vec3(0.8, 0.8, 1.0), vec3(1.0, 1.0, 0.7));\n"
    "void main() {\n"
    "  vec3 N = normalize(vN); vec3 L = normalize(uLight - vPos); vec3 V = normalize(uEye - vPos);\n"
    "  vec3 base = texture(uTex, vUV).rgb * tint[vId % 4];\n"
    "  vec3 env = texture(uEnv, reflect(-V, N)).rgb;\n"
    "  float diff = max(dot(N, L), 0.0);\n"
    "  float spec = pow(max(dot(normalize(L + V), N), 0.0), 32.0);\n"
    "  vec3 c = base * (0.15 + diff) + 0.35 * env + vec3(spec);\n"
    "  if (!gl_FrontFacing) c = vec3(1.0, 0.0, 1.0);\n"
    "  FragColor = vec4(c, 1.0);\n"
    "}\n";

static void look_at(float *m, float ex, float ey, float ez, float cx, float cy, float cz)
{
    float f[3] = { cx - ex, cy - ey, cz - ez }, l = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    f[0] /= l; f[1] /= l; f[2] /= l;
    float s[3] = { f[1] * 0 - f[2] * 1, f[2] * 0 - f[0] * 0, f[0] * 1 - f[1] * 0 };
    l = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]); s[0] /= l; s[1] /= l; s[2] /= l;
    float u[3] = { s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0] };
    float r[16] = { s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0, -(s[0] * ex + s[1] * ey + s[2] * ez), -(u[0] * ex + u[1] * ey + u[2] * ez), f[0] * ex + f[1] * ey + f[2] * ez, 1 };
    memcpy(m, r, sizeof r);
}

static void s_glsl330(void)
{
    glClearColor(0.05f, 0.07f, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    GLuint p = program(vs330, fs330);
    glUseProgram(p);
    /* a cube: 24 vertices (pos, normal, uv) */
    static const float face[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    float vb[24 * 8];
    unsigned ib[36];
    for (int f = 0; f < 6; f++) {
        const float *n = face[f];
        float a[3] = { n[1], n[2], n[0] }, b[3] = { n[1] * a[2] - n[2] * a[1], n[2] * a[0] - n[0] * a[2], n[0] * a[1] - n[1] * a[0] };
        for (int k = 0; k < 4; k++) {
            float sa = (k == 1 || k == 2) ? 1.0f : -1.0f, sb = (k >= 2) ? 1.0f : -1.0f;
            float *v = vb + (f * 4 + k) * 8;
            for (int i = 0; i < 3; i++) { v[i] = n[i] + sa * a[i] + sb * b[i]; v[3 + i] = n[i]; }
            v[6] = sa * 0.5f + 0.5f; v[7] = sb * 0.5f + 0.5f;
        }
        unsigned o = (unsigned)f * 4;
        unsigned q[6] = { o, o + 1, o + 2, o, o + 2, o + 3 };
        memcpy(ib + f * 6, q, sizeof q);
    }
    static const float offs[4][3] = { { -2.2f, 0, 0 }, { 0, 0.5f, -1 }, { 2.3f, 0, 0.5f }, { 0.3f, -1.8f, 1.5f } };
    GLuint vao, vbo[3];
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(3, vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[0]); glBufferData(GL_ARRAY_BUFFER, sizeof vb, vb, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, (void *)0); glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, (void *)12); glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void *)24); glEnableVertexAttribArray(2);
    glBindBuffer(GL_ARRAY_BUFFER, vbo[1]); glBufferData(GL_ARRAY_BUFFER, sizeof offs, offs, GL_STATIC_DRAW);
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, 0, (void *)0); glEnableVertexAttribArray(3); glVertexAttribDivisor(3, 1);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vbo[2]); glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib, ib, GL_STATIC_DRAW);
    float view[16], proj[16] = { 0 };
    look_at(view, 3.5f, 3.0f, 6.5f, 0, 0, 0);
    float fv = 1.0f / tanf(45.0f * 3.14159265f / 360.0f), zn = 0.5f, zf = 50;
    proj[0] = fv; proj[5] = fv; proj[10] = (zf + zn) / (zn - zf); proj[11] = -1; proj[14] = 2 * zf * zn / (zn - zf);
    glUniformMatrix4fv(glGetUniformLocation(p, "uView"), 1, GL_FALSE, view);
    glUniformMatrix4fv(glGetUniformLocation(p, "uProj"), 1, GL_FALSE, proj);
    glUniform3f(glGetUniformLocation(p, "uLight"), 4, 6, 5); glUniform3f(glGetUniformLocation(p, "uEye"), 3.5f, 3.0f, 6.5f);
    glActiveTexture(GL_TEXTURE0);
    GLuint t = checker_tex(32, 4, 1, GL_RGB);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform1i(glGetUniformLocation(p, "uTex"), 0);
    GLuint env;
    glActiveTexture(GL_TEXTURE1);
    glGenTextures(1, &env); glBindTexture(GL_TEXTURE_CUBE_MAP, env);
    for (int f = 0; f < 6; f++) {
        unsigned char img[16 * 16 * 3];
        for (int i = 0; i < 256; i++) { img[i * 3] = (unsigned char)(f & 1 ? 200 : 40 + (i % 16) * 8); img[i * 3 + 1] = (unsigned char)(f & 2 ? 180 : 30 + (i / 16) * 10); img[i * 3 + 2] = (unsigned char)(f & 4 ? 220 : 60); }
        glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)f, 0, GL_RGB, 16, 16, 0, GL_RGB, GL_UNSIGNED_BYTE, img);
    }
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glUniform1i(glGetUniformLocation(p, "uEnv"), 1);
    glDrawElementsInstanced(GL_TRIANGLES, 36, GL_UNSIGNED_INT, (void *)0, 4);
    glBindVertexArray(0); glDeleteVertexArrays(1, &vao); glDeleteBuffers(3, vbo);
    glDeleteTextures(1, &t); glDeleteTextures(1, &env);
    glActiveTexture(GL_TEXTURE0);
    glUseProgram(0); glDeleteProgram(p);
}

/* render to a texture (with a depth renderbuffer), then draw with it; also MRT */
static void s_fbo(void)
{
    GLuint fbo, tex[2], rb;
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(2, tex);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + (GLenum)i, GL_TEXTURE_2D, tex[i], 0);
    }
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 128, 128);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "fbo incomplete\n"); failures++; }
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    glDrawBuffers(2, bufs);
    glViewport(0, 0, 128, 128);
    glClearColor(0.2f, 0.3f, 0.4f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    static const char *vs = "#version 120\nattribute vec3 aPos;\nvarying vec3 p;\nvoid main() { p = aPos; gl_Position = vec4(aPos.xy, aPos.z * 0.5, 1.0); }\n";
    static const char *fs = "#version 120\nvarying vec3 p;\nvoid main() { gl_FragData[0] = vec4(p.xy * 0.5 + 0.5, 0.2, 1.0); gl_FragData[1] = vec4(vec3(gl_FragCoord.z), 1.0); }\n";
    GLuint pr = program(vs, fs);
    glUseProgram(pr);
    glEnable(GL_DEPTH_TEST);
    static const float tri[] = { -0.9f, -0.8f, 0.5f, 0.9f, -0.6f, -0.5f, 0.0f, 0.9f, 0.5f, -0.7f, 0.7f, -0.2f, 0.8f, 0.5f, 0.8f, 0.1f, -0.9f, 0.0f };
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, tri); glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0); glUseProgram(0); glDisable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, W, H);
    ortho2d();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        float x = 8 + (float)i * 124;
        glBegin(GL_QUADS); glTexCoord2f(0, 0); glVertex2f(x, 20); glTexCoord2f(1, 0); glVertex2f(x + 116, 20); glTexCoord2f(1, 1); glVertex2f(x + 116, 136); glTexCoord2f(0, 1); glVertex2f(x, 136); glEnd();
    }
    glDisable(GL_TEXTURE_2D);
    /* blit a part of the fbo, scaled */
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo); glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBlitFramebuffer(0, 0, 128, 128, 40, 150, 216, 250, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glDeleteProgram(pr); glDeleteFramebuffers(1, &fbo); glDeleteTextures(2, tex); glDeleteRenderbuffers(1, &rb);
}

static void s_texgen_clip(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(45, 1, 1, 30);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0, 0, -7);
    glClearColor(0.1f, 0.1f, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    GLuint t = checker_tex(32, 4, 1, GL_RGB);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    /* sphere map */
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP); glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_SPHERE_MAP);
    glEnable(GL_TEXTURE_GEN_S); glEnable(GL_TEXTURE_GEN_T);
    glPushMatrix(); glTranslatef(-1.6f, 1.2f, 0); sphere(1.2f, 32, 24); glPopMatrix();
    /* object linear, clipped by a user plane */
    float ps[] = { 0.5f, 0, 0, 0.5f }, pt[] = { 0, 0.5f, 0, 0.5f };
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR); glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
    glTexGenfv(GL_S, GL_OBJECT_PLANE, ps); glTexGenfv(GL_T, GL_OBJECT_PLANE, pt);
    glPushMatrix(); glTranslatef(1.6f, 1.2f, 0);
    double eq[] = { 0.6, 1, 0.2, 0.3 };
    glClipPlane(GL_CLIP_PLANE0, eq); glEnable(GL_CLIP_PLANE0);
    sphere(1.2f, 32, 24);
    glDisable(GL_CLIP_PLANE0); glPopMatrix();
    /* eye linear on a tilted quad */
    glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR); glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_EYE_LINEAR);
    glTexGenfv(GL_S, GL_EYE_PLANE, ps); glTexGenfv(GL_T, GL_EYE_PLANE, pt);
    glPushMatrix(); glTranslatef(0, -1.5f, 0); glRotatef(-60, 1, 0, 0);
    glBegin(GL_QUADS); glVertex3f(-3, -1.2f, 0); glVertex3f(3, -1.2f, 0); glVertex3f(3, 1.2f, 0); glVertex3f(-3, 1.2f, 0); glEnd();
    glPopMatrix();
    glDisable(GL_TEXTURE_GEN_S); glDisable(GL_TEXTURE_GEN_T);
    glDeleteTextures(1, &t);
}

/* triangles through the near plane and far outside the viewport, large coordinates */
static void s_clip(void)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); perspective(70, 1, 0.5f, 50);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glBegin(GL_TRIANGLES);
    glColor3f(1, 0, 0); glVertex3f(-1, -1, 2); glColor3f(0, 1, 0); glVertex3f(3, -0.5f, -6); glColor3f(0, 0, 1); glVertex3f(-2, 2, -8);
    glColor3f(1, 1, 0); glVertex3f(-300, -2, -10); glColor3f(0, 1, 1); glVertex3f(300, -2, -10); glColor3f(1, 0, 1); glVertex3f(0, -2, 5);
    glColor3f(1, 1, 1); glVertex3f(0.2f, 0.2f, -0.6f); glColor3f(0.2f, 0.2f, 0.2f); glVertex3f(1.5f, 0.3f, -0.3f); glColor3f(0.5f, 0.5f, 1); glVertex3f(0.7f, 1.5f, -70);
    glEnd();
}

typedef struct { const char *name; void (*fn)(void); int core; } scene;
static const scene scenes[] = {
    { "fill_mesh", s_fill_mesh, 0 }, { "fill_edges", s_fill_edges, 0 }, { "depth", s_depth, 0 }, { "stencil", s_stencil, 0 }, { "blend", s_blend, 0 },
    { "tex_filter", s_tex_filter, 0 }, { "tex_mipmap", s_tex_mipmap, 0 }, { "lighting", s_lighting, 0 }, { "fog", s_fog, 0 }, { "texenv", s_texenv, 0 },
    { "multitex", s_multitex, 0 }, { "arrays", s_arrays, 0 }, { "misc", s_misc, 0 }, { "lines_points", s_lines_points, 0 }, { "glsl120", s_glsl120, 0 },
    { "glsl_builtin", s_glsl_builtin, 0 }, { "glsl330", s_glsl330, 1 }, { "fbo", s_fbo, 0 }, { "texgen_clip", s_texgen_clip, 0 }, { "clip", s_clip, 0 },
};

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: scenes OUTDIR [NAME...]\n"); return 2; }
    for (size_t i = 0; i < sizeof scenes / sizeof scenes[0]; i++) {
        int want = argc == 2;
        for (int k = 2; k < argc; k++) if (!strcmp(argv[k], scenes[i].name)) want = 1;
        if (!want) continue;
        if (!harness_init(W, H, scenes[i].core)) return 3;
        glViewport(0, 0, W, H);
        scenes[i].fn();
        glFinish();
        static unsigned char px[W * H * 4];
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
        GLenum e = glGetError();
        if (e) { fprintf(stderr, "%s: GL error 0x%04X\n", scenes[i].name, e); failures++; }
        char path[512];
        snprintf(path, sizeof path, "%s/%s.ppm", argv[1], scenes[i].name);
        FILE *f = fopen(path, "wb");
        if (!f) { perror(path); return 4; }
        fprintf(f, "P6\n%d %d\n255\n", W, H);
        for (int y = H - 1; y >= 0; y--) for (int x = 0; x < W; x++) fwrite(px + (y * W + x) * 4, 1, 3, f);
        fclose(f);
        harness_done();
    }
    failures += harness_jit_check();
    return failures ? 1 : 0;
}
