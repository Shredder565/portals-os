/* glcube.c - the classic: a spinning, lit, textured cube with OpenGL 1.1 (immediate mode, fixed function, GLU). */
#include "gltest.h"
#ifndef GLTEST_HOST
#include <GL/glu.h>
#endif

static GLuint tex;

static void make_texture(void)
{
    static unsigned char img[64 * 64 * 3];
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
        unsigned char *p = img + (y * 64 + x) * 3;
        int c = ((x / 8) ^ (y / 8)) & 1, edge = x < 2 || y < 2 || x > 61 || y > 61;
        p[0] = edge ? 40 : c ? 232 : 250; p[1] = edge ? 25 : c ? 115 : 240; p[2] = edge ? 15 : c ? 26 : 225;       /* Portals orange / cream */
    }
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gluBuild2DMipmaps(GL_TEXTURE_2D, GL_RGB, 64, 64, GL_RGB, GL_UNSIGNED_BYTE, img);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

static void resized(int w, int h)
{
    glViewport(0, 0, w, h);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    gluPerspective(45.0, (double)w / (double)h, 1.0, 50.0);
    glMatrixMode(GL_MODELVIEW);
}

static void face(float nx, float ny, float nz, float ax, float ay, float az, float bx, float by, float bz)
{
    glNormal3f(nx, ny, nz);
    glTexCoord2f(0, 0); glVertex3f(nx - ax - bx, ny - ay - by, nz - az - bz);
    glTexCoord2f(1, 0); glVertex3f(nx + ax - bx, ny + ay - by, nz + az - bz);
    glTexCoord2f(1, 1); glVertex3f(nx + ax + bx, ny + ay + by, nz + az + bz);
    glTexCoord2f(0, 1); glVertex3f(nx - ax + bx, ny - ay + by, nz - az + bz);
}

static void draw(int frame, double t)
{
    (void)frame;
    glClearColor(0.10f, 0.07f, 0.05f, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glLoadIdentity();
    gluLookAt(0, 1.2, 6, 0, 0, 0, 0, 1, 0);
    float lp[] = { 3, 4, 5, 1 };
    glLightfv(GL_LIGHT0, GL_POSITION, lp);
    glRotatef((float)t * 40.0f, 0, 1, 0);
    glRotatef((float)t * 25.0f + 20.0f, 1, 0, 0);
    glEnable(GL_TEXTURE_2D);
    glBegin(GL_QUADS);
    face(0, 0, 1, 1, 0, 0, 0, 1, 0); face(0, 0, -1, -1, 0, 0, 0, 1, 0);
    face(1, 0, 0, 0, 0, -1, 0, 1, 0); face(-1, 0, 0, 0, 0, 1, 0, 1, 0);
    face(0, 1, 0, 1, 0, 0, 0, 0, -1); face(0, -1, 0, 1, 0, 0, 0, 0, 1);
    glEnd();
    glDisable(GL_TEXTURE_2D);
}

int main(int argc, char **argv)
{
    if (!gt_window("glcube", "Portals GL - cube (OpenGL 1.1)")) return 1;
    HGLRC rc = wglCreateContext(g_dc);
    if (!rc || !wglMakeCurrent(g_dc, rc)) { gt_log("FAIL wglCreateContext / wglMakeCurrent"); return 1; }
    glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
    glEnable(GL_LIGHTING); glEnable(GL_LIGHT0);
    float amb[] = { 0.25f, 0.25f, 0.25f, 1 }, dif[] = { 1, 1, 1, 1 }, spec[] = { 0.6f, 0.6f, 0.6f, 1 };
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, dif); glLightfv(GL_LIGHT0, GL_SPECULAR, spec);
    glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, dif); glMaterialfv(GL_FRONT, GL_SPECULAR, spec); glMaterialf(GL_FRONT, GL_SHININESS, 40);
    glLightModeli(0x81F8 /* GL_LIGHT_MODEL_COLOR_CONTROL */, 0x81FA /* GL_SEPARATE_SPECULAR_COLOR */);
    make_texture();
    gt_run(argc, argv, draw, resized);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    gt_log("exit");
    return 0;
}
