/*
 * gears.c - the three gears of glxgears (Brian Paul's public-domain demo,
 * rewritten for Win32): display lists, flat and smooth shading, one light.
 */
#include "gltest.h"

static GLuint gear1, gear2, gear3;
static float view_rotx = 20, view_roty = 30;

static void gear(float inner, float outer, float width, int teeth, float depth)
{
    float r0 = inner, r1 = outer - depth / 2, r2 = outer + depth / 2, da = 2 * (float)M_PI / (float)teeth / 4;
    glShadeModel(GL_FLAT);
    glNormal3f(0, 0, 1);
    glBegin(GL_QUAD_STRIP);                                   /* front face */
    for (int i = 0; i <= teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glVertex3f(r0 * cosf(a), r0 * sinf(a), width * 0.5f); glVertex3f(r1 * cosf(a), r1 * sinf(a), width * 0.5f);
        if (i < teeth) { glVertex3f(r0 * cosf(a), r0 * sinf(a), width * 0.5f); glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), width * 0.5f); }
    }
    glEnd();
    glBegin(GL_QUADS);                                        /* front sides of teeth */
    for (int i = 0; i < teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glVertex3f(r1 * cosf(a), r1 * sinf(a), width * 0.5f); glVertex3f(r2 * cosf(a + da), r2 * sinf(a + da), width * 0.5f);
        glVertex3f(r2 * cosf(a + 2 * da), r2 * sinf(a + 2 * da), width * 0.5f); glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), width * 0.5f);
    }
    glEnd();
    glNormal3f(0, 0, -1);
    glBegin(GL_QUAD_STRIP);                                   /* back face */
    for (int i = 0; i <= teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glVertex3f(r1 * cosf(a), r1 * sinf(a), -width * 0.5f); glVertex3f(r0 * cosf(a), r0 * sinf(a), -width * 0.5f);
        if (i < teeth) { glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), -width * 0.5f); glVertex3f(r0 * cosf(a), r0 * sinf(a), -width * 0.5f); }
    }
    glEnd();
    glBegin(GL_QUADS);                                        /* back sides of teeth */
    for (int i = 0; i < teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), -width * 0.5f); glVertex3f(r2 * cosf(a + 2 * da), r2 * sinf(a + 2 * da), -width * 0.5f);
        glVertex3f(r2 * cosf(a + da), r2 * sinf(a + da), -width * 0.5f); glVertex3f(r1 * cosf(a), r1 * sinf(a), -width * 0.5f);
    }
    glEnd();
    glBegin(GL_QUAD_STRIP);                                   /* outward faces of teeth */
    for (int i = 0; i < teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glVertex3f(r1 * cosf(a), r1 * sinf(a), width * 0.5f); glVertex3f(r1 * cosf(a), r1 * sinf(a), -width * 0.5f);
        float u = r2 * cosf(a + da) - r1 * cosf(a), v = r2 * sinf(a + da) - r1 * sinf(a), len = sqrtf(u * u + v * v);
        u /= len; v /= len;
        glNormal3f(v, -u, 0);
        glVertex3f(r2 * cosf(a + da), r2 * sinf(a + da), width * 0.5f); glVertex3f(r2 * cosf(a + da), r2 * sinf(a + da), -width * 0.5f);
        glNormal3f(cosf(a), sinf(a), 0);
        glVertex3f(r2 * cosf(a + 2 * da), r2 * sinf(a + 2 * da), width * 0.5f); glVertex3f(r2 * cosf(a + 2 * da), r2 * sinf(a + 2 * da), -width * 0.5f);
        u = r1 * cosf(a + 3 * da) - r2 * cosf(a + 2 * da); v = r1 * sinf(a + 3 * da) - r2 * sinf(a + 2 * da);
        glNormal3f(v, -u, 0);
        glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), width * 0.5f); glVertex3f(r1 * cosf(a + 3 * da), r1 * sinf(a + 3 * da), -width * 0.5f);
        glNormal3f(cosf(a), sinf(a), 0);
    }
    glVertex3f(r1, 0, width * 0.5f); glVertex3f(r1, 0, -width * 0.5f);
    glEnd();
    glShadeModel(GL_SMOOTH);
    glBegin(GL_QUAD_STRIP);                                   /* inside radius cylinder */
    for (int i = 0; i <= teeth; i++) {
        float a = (float)i * 2 * (float)M_PI / (float)teeth;
        glNormal3f(-cosf(a), -sinf(a), 0);
        glVertex3f(r0 * cosf(a), r0 * sinf(a), -width * 0.5f); glVertex3f(r0 * cosf(a), r0 * sinf(a), width * 0.5f);
    }
    glEnd();
}

static void resized(int w, int h)
{
    float hh = (float)h / (float)w;
    glViewport(0, 0, w, h);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glFrustum(-1.0, 1.0, -hh, hh, 5.0, 60.0);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glTranslatef(0, 0, -40);
}

static void draw(int frame, double t)
{
    (void)frame;
    float angle = (float)t * 70.0f;
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glPushMatrix();
    glRotatef(view_rotx, 1, 0, 0); glRotatef(view_roty, 0, 1, 0);
    glPushMatrix(); glTranslatef(-3.0f, -2.0f, 0); glRotatef(angle, 0, 0, 1); glCallList(gear1); glPopMatrix();
    glPushMatrix(); glTranslatef(3.1f, -2.0f, 0); glRotatef(-2 * angle - 9, 0, 0, 1); glCallList(gear2); glPopMatrix();
    glPushMatrix(); glTranslatef(-3.1f, 4.2f, 0); glRotatef(-2 * angle - 25, 0, 0, 1); glCallList(gear3); glPopMatrix();
    glPopMatrix();
}

int main(int argc, char **argv)
{
    if (!gt_window("gears", "Portals GL - gears")) return 1;
    HGLRC rc = wglCreateContext(g_dc);
    if (!rc || !wglMakeCurrent(g_dc, rc)) { gt_log("FAIL wglCreateContext / wglMakeCurrent"); return 1; }
    static float pos[4] = { 5, 5, 10, 0 }, red[4] = { 0.8f, 0.1f, 0, 1 }, green[4] = { 0, 0.8f, 0.2f, 1 }, blue[4] = { 0.2f, 0.2f, 1, 1 };
    glLightfv(GL_LIGHT0, GL_POSITION, pos);
    glEnable(GL_CULL_FACE); glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); glEnable(GL_DEPTH_TEST);
    gear1 = glGenLists(1); glNewList(gear1, GL_COMPILE); glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, red); gear(1.0f, 4.0f, 1.0f, 20, 0.7f); glEndList();
    gear2 = glGenLists(1); glNewList(gear2, GL_COMPILE); glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, green); gear(0.5f, 2.0f, 2.0f, 10, 0.7f); glEndList();
    gear3 = glGenLists(1); glNewList(gear3, GL_COMPILE); glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, blue); gear(1.3f, 2.0f, 0.5f, 10, 0.7f); glEndList();
    glEnable(GL_NORMALIZE);
    gt_run(argc, argv, draw, resized);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    gt_log("exit");
    return 0;
}
