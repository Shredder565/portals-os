/*
 * glref.c - the reference of the Direct3D scenes: the same scenes drawn
 * with OpenGL. Built twice, like tests/opengl/conf/scenes.c: against
 * Portals GL (our own GL path: tests/opengl/conf/host.c) and against Mesa
 * llvmpipe (ref.c, an implementation that shares nothing with ours).
 * Images are written top row first, as Direct3D has them.
 *
 *   glref OUTDIR [NAME...]
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include "common.h"

int harness_init(int w, int h, int core);
void harness_done(void);
static int failures;

/* Direct3D 9 maps clip space onto pixel centres at integer coordinates: seen from OpenGL (and Direct3D 10+),
 * the whole image is half a pixel to the right and down. The Direct3D 9 scenes' twins shift their projection. */
static int half_pixel = 1, rt_w = SW, rt_h = SH;
static void load_projection(const float *proj)
{
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    if (half_pixel) glTranslatef(1.0f / (float)rt_w, -1.0f / (float)rt_h, 0);
    glMultMatrixf(proj);
    glMatrixMode(GL_MODELVIEW);
}

static GLuint make_texture(unsigned (*fn)(int, int, int), int size, int mips)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    int levels = 1;
    if (mips) for (int s = size; s > 1; s >>= 1) levels++;
    for (int l = 0; l < levels; l++) {
        int s = size >> l;
        unsigned *px = tex_level(fn, size, l);
        unsigned char *rgba = malloc((size_t)s * s * 4);
        for (int i = 0; i < s * s; i++) { rgba[i * 4] = (unsigned char)(px[i] >> 16); rgba[i * 4 + 1] = (unsigned char)(px[i] >> 8); rgba[i * 4 + 2] = (unsigned char)px[i]; rgba[i * 4 + 3] = (unsigned char)(px[i] >> 24); }
        glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, s, s, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        free(rgba); free(px);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mips ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return t;
}
static void set_camera(float t, float aspect)
{
    float world[16], view[16], proj[16];
    scene_world(world, t); scene_camera(view); proj_gl(proj, 45.0f, aspect, 1.0f, 50.0f);
    load_projection(proj);
    glLoadMatrixf(view);
    float lp[4] = { -LIGHT_DIR[0], -LIGHT_DIR[1], -LIGHT_DIR[2], 0 };
    glLightfv(GL_LIGHT0, GL_POSITION, lp);              /* a direction in world space, like Direct3D's */
    glMultMatrixf(world);
}
static void begin(void)
{
    glClearColor(CLEAR_RGB[0], CLEAR_RGB[1], CLEAR_RGB[2], 1);
    glClearDepth(1.0); glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
    glEnable(GL_CULL_FACE);
}
static void draw_cube(void)
{
    glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_NORMAL_ARRAY); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glVertexPointer(3, GL_FLOAT, sizeof(cube_vertex), cube_v[0].p); glNormalPointer(GL_FLOAT, sizeof(cube_vertex), cube_v[0].n);
    glTexCoordPointer(2, GL_FLOAT, sizeof(cube_vertex), cube_v[0].uv);
    glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, cube_i);
    glDisableClientState(GL_VERTEX_ARRAY); glDisableClientState(GL_NORMAL_ARRAY); glDisableClientState(GL_TEXTURE_COORD_ARRAY);
}
static void lit_material(int specular)
{
    float one[4] = { 1, 1, 1, 1 }, spec[4] = { 0.6f, 0.6f, 0.6f, 1 }, amb[4] = { 0.25f, 0.25f, 0.25f, 1 }, zero[4] = { 0, 0, 0, 1 };
    glEnable(GL_LIGHTING); glEnable(GL_LIGHT0);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, one); glLightfv(GL_LIGHT0, GL_SPECULAR, specular ? spec : zero); glLightfv(GL_LIGHT0, GL_AMBIENT, zero);
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb); glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, 1);
    glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL, GL_SEPARATE_SPECULAR_COLOR);
    glMaterialfv(GL_FRONT, GL_AMBIENT_AND_DIFFUSE, one); glMaterialfv(GL_FRONT, GL_SPECULAR, spec); glMaterialf(GL_FRONT, GL_SHININESS, 40);
}

static void scene_ff_cube(void)
{
    begin();
    lit_material(1);
    set_camera(0, 1.0f);
    make_texture(tex_checker, 64, 1);
    glEnable(GL_TEXTURE_2D);
    draw_cube();
}

static void quad_tl(float x0, float y0, float x1, float y1, unsigned c0, unsigned c1)
{
    glBegin(GL_TRIANGLE_STRIP);
    #define COL(c) glColor4ub((GLubyte)((c) >> 16), (GLubyte)((c) >> 8), (GLubyte)(c), (GLubyte)((c) >> 24))
    /* edges on pixel boundaries (Direct3D 9: k - 0.5), so the fill rules of the two APIs have nothing to decide */
    x0 -= 0.5f; y0 -= 0.5f; x1 -= 0.5f; y1 -= 0.5f;
    COL(c0); glTexCoord2f(0, 0); glVertex2f(x0, y0);
    COL(c1); glTexCoord2f(1, 0); glVertex2f(x1, y0);
    COL(c0); glTexCoord2f(0, 1); glVertex2f(x0, y1);
    COL(c1); glTexCoord2f(1, 1); glVertex2f(x1, y1);
    #undef COL
    glEnd();
}
#define ARGB(a, r, g, b) (((unsigned)(a) << 24) | ((unsigned)(r) << 16) | ((unsigned)(g) << 8) | (unsigned)(b))
static void scene_ff_states(void)
{
    begin();
    glDisable(GL_CULL_FACE); glDisable(GL_DEPTH_TEST);
    /* Direct3D 9 screen coordinates: pixel centres at integers, y down */
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, SW, SH, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0.5f, 0.5f, 0);
    quad_tl(16, 16, 240, 112, ARGB(255, 30, 60, 200), ARGB(255, 220, 200, 40));
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    quad_tl(64, 40, 200, 150, ARGB(128, 255, 40, 40), ARGB(200, 40, 255, 80));
    glDisable(GL_BLEND);
    GLuint t = make_texture(tex_dots, 64, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 128.0f / 255.0f);
    quad_tl(20, 130, 148, 240, 0xFFFFFFFFu, 0xFFFFFFFFu);
    glDisable(GL_ALPHA_TEST); glDisable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    (void)t;
    glEnable(GL_SCISSOR_TEST); glScissor(150, SH - 236, 236 - 150, 236 - 120);
    glEnable(GL_STENCIL_TEST); glStencilFunc(GL_ALWAYS, 1, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); glColorMask(0, 0, 0, 0);
    quad_tl(170, 100, 250, 200, 0, 0);
    glColorMask(1, 1, 1, 1); glStencilFunc(GL_EQUAL, 1, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    quad_tl(140, 140, 256, 256, ARGB(255, 250, 250, 250), ARGB(255, 90, 200, 250));
    glDisable(GL_STENCIL_TEST); glDisable(GL_SCISSOR_TEST);
    float view[16], proj[16];
    m_lookat(view, 0, 0.6f, 3.0f, 0, 0, -4); proj_gl(proj, 45.0f, 1.0f, 0.5f, 40.0f);
    load_projection(proj); glLoadMatrixf(view);
    glEnable(GL_DEPTH_TEST);
    float fc[4] = { CLEAR_RGB[0], CLEAR_RGB[1], CLEAR_RGB[2], 1 };
    glEnable(GL_FOG); glFogi(GL_FOG_MODE, GL_LINEAR); glFogf(GL_FOG_START, 2.0f); glFogf(GL_FOG_END, 14.0f); glFogfv(GL_FOG_COLOR, fc);
    for (int i = 0; i < 6; i++) {
        float z = -(float)i * 2.0f, x = -1.6f + (float)i * 0.25f;
        glColor4ub((GLubyte)(255 - i * 30), (GLubyte)(120 + i * 20), 60, 255);
        glBegin(GL_TRIANGLE_STRIP);
        glVertex3f(x, -0.9f, z); glVertex3f(x + 0.7f, -0.9f, z); glVertex3f(x, -0.2f, z); glVertex3f(x + 0.7f, -0.2f, z);
        glEnd();
    }
    glDisable(GL_FOG);
}

static void scene_ff_multitex(void)
{
    begin();
    lit_material(0);
    set_camera(30, 1.0f);
    glActiveTexture(GL_TEXTURE0);
    make_texture(tex_checker, 64, 1);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glActiveTexture(GL_TEXTURE1);
    make_texture(tex_dots, 64, 0);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_ADD);
    glMatrixMode(GL_TEXTURE); glLoadIdentity(); glScalef(2, 2, 1); glMatrixMode(GL_MODELVIEW);
    glClientActiveTexture(GL_TEXTURE1);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY); glTexCoordPointer(2, GL_FLOAT, sizeof(cube_vertex), cube_v[0].uv);
    glClientActiveTexture(GL_TEXTURE0);
    draw_cube();
    glClientActiveTexture(GL_TEXTURE1); glDisableClientState(GL_TEXTURE_COORD_ARRAY); glClientActiveTexture(GL_TEXTURE0);
    glActiveTexture(GL_TEXTURE0);
}

/* the GLSL twin of shaders/phong9_*.hlsl (and of phong11.hlsl) */
static const char *phong_vs =
    "#version 120\n"
    "attribute vec3 aPos; attribute vec3 aNrm; attribute vec2 aUV;\n"
    "uniform mat4 uWVP; uniform mat4 uWorld;\n"
    "varying vec2 vUV; varying vec3 vNrm; varying vec3 vPos;\n"
    "void main() { gl_Position = uWVP * vec4(aPos, 1.0); vNrm = (uWorld * vec4(aNrm, 0.0)).xyz; vPos = (uWorld * vec4(aPos, 1.0)).xyz; vUV = aUV; }\n";
static const char *phong_fs =
    "#version 120\n"
    "varying vec2 vUV; varying vec3 vNrm; varying vec3 vPos;\n"
    "uniform vec4 uLight; uniform vec4 uEye; uniform vec4 uTint; uniform sampler2D uTex;\n"
    "void main() {\n"
    "    vec3 n = normalize(vNrm); vec3 l = -normalize(uLight.xyz); vec3 v = normalize(uEye.xyz - vPos);\n"
    "    float d = clamp(dot(n, l), 0.0, 1.0);\n"
    "    vec3 h = normalize(l + v);\n"
    "    float s = pow(clamp(dot(n, h), 0.0, 1.0), 40.0);\n"
    "    vec4 c = texture2D(uTex, vUV) * uTint;\n"
    "    gl_FragColor = vec4(c.rgb * (0.25 + d) + 0.6 * s, c.a);\n"
    "}\n";
static GLuint build(const char *vs, const char *fs)
{
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    GLint ok = 0;
    char log[1024];
    glShaderSource(v, 1, &vs, NULL); glCompileShader(v); glGetShaderiv(v, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(v, sizeof log, NULL, log); fprintf(stderr, "glref vertex shader: %s\n", log); failures++; }
    glShaderSource(f, 1, &fs, NULL); glCompileShader(f); glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(f, sizeof log, NULL, log); fprintf(stderr, "glref fragment shader: %s\n", log); failures++; }
    glAttachShader(p, v); glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos"); glBindAttribLocation(p, 1, "aNrm"); glBindAttribLocation(p, 2, "aUV");
    glLinkProgram(p); glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { glGetProgramInfoLog(p, sizeof log, NULL, log); fprintf(stderr, "glref link: %s\n", log); failures++; }
    return p;
}
static void shader_cube(float t, float tr, float tg, float tb)
{
    GLuint p = build(phong_vs, phong_fs);
    float world[16], view[16], proj[16], wvp[16];
    scene_world(world, t); scene_camera(view); proj_gl(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    m_mul(world, view, wvp); m_mul(wvp, proj, wvp);
    if (half_pixel) { float hp[16]; m_translate(hp, 1.0f / (float)rt_w, -1.0f / (float)rt_h, 0); m_mul(wvp, hp, wvp); }
    glUseProgram(p);
    glUniformMatrix4fv(glGetUniformLocation(p, "uWVP"), 1, GL_FALSE, wvp); glUniformMatrix4fv(glGetUniformLocation(p, "uWorld"), 1, GL_FALSE, world);
    glUniform4f(glGetUniformLocation(p, "uLight"), LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0);
    glUniform4f(glGetUniformLocation(p, "uEye"), 2.2f, 1.8f, 3.5f, 1); glUniform4f(glGetUniformLocation(p, "uTint"), tr, tg, tb, 1);
    glUniform1i(glGetUniformLocation(p, "uTex"), 0);
    make_texture(tex_checker, 64, 1);
    glEnableVertexAttribArray(0); glEnableVertexAttribArray(1); glEnableVertexAttribArray(2);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(cube_vertex), cube_v[0].p); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(cube_vertex), cube_v[0].n);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(cube_vertex), cube_v[0].uv);
    glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, cube_i);
    glDisableVertexAttribArray(0); glDisableVertexAttribArray(1); glDisableVertexAttribArray(2);
    glUseProgram(0);
}
static void scene_shader_sm3(void) { begin(); shader_cube(0, 1.0f, 0.9f, 0.8f); }
static void scene_shader_sm2(void) { begin(); shader_cube(50, 1.0f, 0.9f, 0.8f); }

static void scene_rt(void)
{
    GLuint fbo, rt, rb;
    glGenTextures(1, &rt); glBindTexture(GL_TEXTURE_2D, rt);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 128, 128);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "glref: framebuffer incomplete\n"); failures++; }
    glViewport(0, 0, 128, 128); rt_w = rt_h = 128;
    glClearColor(20 / 255.0f, 50 / 255.0f, 90 / 255.0f, 1); glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glEnable(GL_CULL_FACE);
    lit_material(1);
    set_camera(70, 1.0f);
    GLuint t = make_texture(tex_checker, 64, 1);
    glEnable(GL_TEXTURE_2D);
    draw_cube();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SW, SH); rt_w = SW; rt_h = SH;
    begin();
    glDisable(GL_LIGHTING); glDisable(GL_CULL_FACE);
    glBindTexture(GL_TEXTURE_2D, rt);
    (void)t;
    float world[16], view[16], proj[16];
    m_rot(world, -35, 0, 1, 0); m_lookat(view, 0, 0.4f, 3.2f, 0, 0, 0); proj_gl(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    load_projection(proj); glLoadMatrixf(view); glMultMatrixf(world);
    /* the image a Direct3D render target holds has v = 0 at the top; OpenGL's has t = 0 at the bottom */
    glBegin(GL_TRIANGLE_STRIP);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, 1); glVertex3f(-1, 1, 0);
    glColor4ub(255, 192, 192, 255); glTexCoord2f(1, 1); glVertex3f(1, 1, 0);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, 0); glVertex3f(-1, -1, 0);
    glColor4ub(192, 255, 192, 255); glTexCoord2f(1, 0); glVertex3f(1, -1, 0);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glBlitFramebuffer(16, 16, 112, 112, 176, SH - 80, 248, SH - 8, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glEnable(GL_SCISSOR_TEST); glScissor(8, SH - 24, 32, 16);
    glClearColor(240 / 255.0f, 200 / 255.0f, 20 / 255.0f, 1); glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}

#include "glref11.h"

static const struct { const char *name; void (*fn)(void); } scenes[] = {
    { "ff_cube", scene_ff_cube }, { "ff_states", scene_ff_states }, { "ff_multitex", scene_ff_multitex },
    { "shader_sm3", scene_shader_sm3 }, { "shader_sm2", scene_shader_sm2 }, { "rt", scene_rt }, { "ff_dxt", scene_ff_dxt },
#include "glref11.inc"
};

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: glref OUTDIR [NAME...]\n"); return 2; }
    make_cube();
    for (size_t i = 0; i < sizeof scenes / sizeof scenes[0]; i++) {
        int want = argc == 2;
        for (int a = 2; a < argc; a++) if (!strcmp(argv[a], scenes[i].name)) want = 1;
        if (!want) continue;
        if (!harness_init(SW, SH, 0)) return 3;
        glViewport(0, 0, SW, SH);
        scenes[i].fn();
        glFinish();
        static unsigned char px[SW * SH * 4], rgb[SW * SH * 3];
        glReadPixels(0, 0, SW, SH, GL_RGBA, GL_UNSIGNED_BYTE, px);
        GLenum e = glGetError();
        if (e) { fprintf(stderr, "glref %s: GL error 0x%04X\n", scenes[i].name, e); failures++; }
        for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) memcpy(rgb + (y * SW + x) * 3, px + ((SH - 1 - y) * SW + x) * 4, 3);
        char path[600];
        snprintf(path, sizeof path, "%s/%s.ppm", argv[1], scenes[i].name);
        if (!write_ppm(path, rgb, SW, SH)) failures++;
        harness_done();
    }
    return failures ? 1 : 0;
}
