/*
 * gl33.c - an OpenGL 3.3 core profile program: wglCreateContextAttribsARB,
 * every post-1.1 function through wglGetProcAddress, GLSL 3.30 shaders
 * (Phong lighting with two lights in a loop, a texture, a procedural
 * background), VAO + VBO + index buffer, instanced drawing.
 */
#define GLTEST_CORE 1
#include "gltest.h"
#include <GL/glext.h>
#ifndef GLTEST_HOST
#include <GL/wglext.h>
#endif

#define GLF(ret, name, ...) static ret (APIENTRY *name)(__VA_ARGS__)
GLF(GLuint, pglCreateShader, GLenum); GLF(void, pglShaderSource, GLuint, GLsizei, const GLchar *const *, const GLint *); GLF(void, pglCompileShader, GLuint);
GLF(void, pglGetShaderiv, GLuint, GLenum, GLint *); GLF(void, pglGetShaderInfoLog, GLuint, GLsizei, GLsizei *, GLchar *); GLF(GLuint, pglCreateProgram, void);
GLF(void, pglAttachShader, GLuint, GLuint); GLF(void, pglLinkProgram, GLuint); GLF(void, pglGetProgramiv, GLuint, GLenum, GLint *);
GLF(void, pglGetProgramInfoLog, GLuint, GLsizei, GLsizei *, GLchar *); GLF(void, pglUseProgram, GLuint); GLF(GLint, pglGetUniformLocation, GLuint, const GLchar *);
GLF(void, pglUniformMatrix4fv, GLint, GLsizei, GLboolean, const GLfloat *); GLF(void, pglUniform3fv, GLint, GLsizei, const GLfloat *);
GLF(void, pglUniform1i, GLint, GLint); GLF(void, pglUniform1f, GLint, GLfloat); GLF(void, pglUniform3f, GLint, GLfloat, GLfloat, GLfloat);
GLF(void, pglGenVertexArrays, GLsizei, GLuint *); GLF(void, pglBindVertexArray, GLuint); GLF(void, pglGenBuffers, GLsizei, GLuint *);
GLF(void, pglBindBuffer, GLenum, GLuint); GLF(void, pglBufferData, GLenum, GLsizeiptr, const void *, GLenum);
GLF(void, pglVertexAttribPointer, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *); GLF(void, pglEnableVertexAttribArray, GLuint);
GLF(void, pglVertexAttribDivisor, GLuint, GLuint); GLF(void, pglDrawElementsInstanced, GLenum, GLsizei, GLenum, const void *, GLsizei);
GLF(void, pglGenerateMipmap, GLenum); GLF(void, pglActiveTexture, GLenum); GLF(const GLubyte *, pglGetStringi, GLenum, GLuint);

static int load_gl(void)
{
    int missing = 0;
    #define L(n) do { p##n = (void *)wglGetProcAddress(#n); if (!p##n) { gt_log("FAIL wglGetProcAddress(%s)", #n); missing++; } } while (0)
    L(glCreateShader); L(glShaderSource); L(glCompileShader); L(glGetShaderiv); L(glGetShaderInfoLog); L(glCreateProgram); L(glAttachShader); L(glLinkProgram);
    L(glGetProgramiv); L(glGetProgramInfoLog); L(glUseProgram); L(glGetUniformLocation); L(glUniformMatrix4fv); L(glUniform3fv); L(glUniform1i); L(glUniform1f);
    L(glUniform3f); L(glGenVertexArrays); L(glBindVertexArray); L(glGenBuffers); L(glBindBuffer); L(glBufferData); L(glVertexAttribPointer);
    L(glEnableVertexAttribArray); L(glVertexAttribDivisor); L(glDrawElementsInstanced); L(glGenerateMipmap); L(glActiveTexture); L(glGetStringi);
    return !missing;
}

static const char *vs_src =
    "#version 330 core\n"
    "layout(location = 0) in vec3 aPos;\n"
    "layout(location = 1) in vec3 aNormal;\n"
    "layout(location = 2) in vec2 aUV;\n"
    "layout(location = 3) in vec4 aInst;          // xyz offset, w phase\n"
    "uniform mat4 uViewProj;\n"
    "uniform float uTime;\n"
    "out vec3 vNormal; out vec3 vWorld; out vec2 vUV; flat out int vInst;\n"
    "mat3 rotY(float a) { float c = cos(a), s = sin(a); return mat3(c, 0.0, -s, 0.0, 1.0, 0.0, s, 0.0, c); }\n"
    "mat3 rotX(float a) { float c = cos(a), s = sin(a); return mat3(1.0, 0.0, 0.0, 0.0, c, s, 0.0, -s, c); }\n"
    "void main() {\n"
    "    mat3 r = rotY(uTime * 0.9 + aInst.w) * rotX(uTime * 0.6 + aInst.w * 2.0);\n"
    "    vec3 w = r * (aPos * 0.55) + aInst.xyz;\n"
    "    vNormal = r * aNormal; vWorld = w; vUV = aUV; vInst = gl_InstanceID;\n"
    "    gl_Position = uViewProj * vec4(w, 1.0);\n"
    "}\n";
static const char *fs_src =
    "#version 330 core\n"
    "in vec3 vNormal; in vec3 vWorld; in vec2 vUV; flat in int vInst;\n"
    "uniform sampler2D uTex;\n"
    "uniform vec3 uEye;\n"
    "uniform vec3 uLightPos[2];\n"
    "uniform vec3 uLightColor[2];\n"
    "out vec4 FragColor;\n"
    "vec3 palette(int i) { float h = float(i) * 0.37; return 0.55 + 0.45 * cos(6.28318 * (h + vec3(0.0, 0.33, 0.67))); }\n"
    "void main() {\n"
    "    vec3 N = normalize(vNormal), V = normalize(uEye - vWorld);\n"
    "    vec3 albedo = texture(uTex, vUV).rgb * palette(vInst);\n"
    "    vec3 c = albedo * 0.12;\n"
    "    for (int i = 0; i < 2; i++) {\n"
    "        vec3 L = uLightPos[i] - vWorld;\n"
    "        float d = length(L);\n"
    "        L /= d;\n"
    "        float ndl = dot(N, L);\n"
    "        if (ndl <= 0.0) continue;\n"
    "        float att = 1.0 / (1.0 + 0.03 * d * d);\n"
    "        vec3 H = normalize(L + V);\n"
    "        c += uLightColor[i] * att * (albedo * ndl + 0.5 * pow(max(dot(N, H), 0.0), 48.0));\n"
    "    }\n"
    "    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0);\n"
    "    c += 0.25 * rim * vec3(0.9, 0.45, 0.1);\n"
    "    FragColor = vec4(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)), 1.0);\n"
    "}\n";
static const char *bg_vs =
    "#version 330 core\n"
    "out vec2 p;\n"
    "void main() { vec2 q = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1)) * 2.0 - 1.0; p = q; gl_Position = vec4(q, 0.999, 1.0); }\n";
static const char *bg_fs =
    "#version 330 core\n"
    "in vec2 p; uniform float uTime; out vec4 o;\n"
    "void main() {\n"
    "    float r = length(p * vec2(1.33, 1.0));\n"
    "    float ring = smoothstep(0.02, 0.0, abs(r - 0.95 - 0.02 * sin(uTime))) + 0.5 * smoothstep(0.03, 0.0, abs(r - 1.25));\n"
    "    vec3 c = mix(vec3(0.10, 0.065, 0.045), vec3(0.35, 0.21, 0.125), p.y * 0.5 + 0.5) + ring * vec3(0.91, 0.45, 0.10) * 0.35;\n"
    "    o = vec4(c, 1.0);\n"
    "}\n";

static GLuint prog, bg_prog, vao, bg_vao, tex;
static float proj[16];

static GLuint build(const char *vs, const char *fs)
{
    GLuint v = pglCreateShader(GL_VERTEX_SHADER), f = pglCreateShader(GL_FRAGMENT_SHADER), p = pglCreateProgram();
    GLint ok;
    char log[1024];
    pglShaderSource(v, 1, &vs, NULL); pglCompileShader(v); pglGetShaderiv(v, GL_COMPILE_STATUS, &ok);
    if (!ok) { pglGetShaderInfoLog(v, sizeof log, NULL, log); gt_log("FAIL vertex shader: %s", log); }
    pglShaderSource(f, 1, &fs, NULL); pglCompileShader(f); pglGetShaderiv(f, GL_COMPILE_STATUS, &ok);
    if (!ok) { pglGetShaderInfoLog(f, sizeof log, NULL, log); gt_log("FAIL fragment shader: %s", log); }
    pglAttachShader(p, v); pglAttachShader(p, f); pglLinkProgram(p); pglGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { pglGetProgramInfoLog(p, sizeof log, NULL, log); gt_log("FAIL link: %s", log); }
    return p;
}

static void mul(float *o, const float *a, const float *b)
{
    float r[16];
    for (int c = 0; c < 4; c++) for (int w = 0; w < 4; w++) r[c * 4 + w] = a[w] * b[c * 4] + a[4 + w] * b[c * 4 + 1] + a[8 + w] * b[c * 4 + 2] + a[12 + w] * b[c * 4 + 3];
    memcpy(o, r, sizeof r);
}

static void resized(int w, int h)
{
    glViewport(0, 0, w, h);
    float f = 1.0f / tanf(50.0f * 3.14159265f / 360.0f), zn = 0.5f, zf = 60.0f;
    memset(proj, 0, sizeof proj);
    proj[0] = f * (float)h / (float)w; proj[5] = f; proj[10] = (zf + zn) / (zn - zf); proj[11] = -1; proj[14] = 2 * zf * zn / (zn - zf);
}

static void draw(int frame, double t)
{
    (void)frame;
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDepthMask(GL_FALSE);
    pglUseProgram(bg_prog);
    pglUniform1f(pglGetUniformLocation(bg_prog, "uTime"), (float)t);
    pglBindVertexArray(bg_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDepthMask(GL_TRUE);

    float ex = 7.5f * sinf((float)t * 0.3f), ey = 3.5f, ez = 7.5f * cosf((float)t * 0.3f);
    float fw[3] = { -ex, -ey, -ez }, l = sqrtf(fw[0] * fw[0] + fw[1] * fw[1] + fw[2] * fw[2]);
    fw[0] /= l; fw[1] /= l; fw[2] /= l;
    float s[3] = { -fw[2], 0, fw[0] };
    l = sqrtf(s[0] * s[0] + s[2] * s[2]); s[0] /= l; s[2] /= l;
    float u[3] = { s[1] * fw[2] - s[2] * fw[1], s[2] * fw[0] - s[0] * fw[2], s[0] * fw[1] - s[1] * fw[0] };
    float view[16] = { s[0], u[0], -fw[0], 0, s[1], u[1], -fw[1], 0, s[2], u[2], -fw[2], 0,
                       -(s[0] * ex + s[1] * ey + s[2] * ez), -(u[0] * ex + u[1] * ey + u[2] * ez), fw[0] * ex + fw[1] * ey + fw[2] * ez, 1 };
    float vp[16];
    mul(vp, proj, view);
    pglUseProgram(prog);
    pglUniformMatrix4fv(pglGetUniformLocation(prog, "uViewProj"), 1, GL_FALSE, vp);
    pglUniform1f(pglGetUniformLocation(prog, "uTime"), (float)t);
    pglUniform3f(pglGetUniformLocation(prog, "uEye"), ex, ey, ez);
    float lp[6] = { 4.0f * cosf((float)t), 3.0f, 4.0f * sinf((float)t), -3.0f, 4.0f, 2.0f }, lc[6] = { 1.0f, 0.95f, 0.85f, 0.35f, 0.5f, 1.0f };
    pglUniform3fv(pglGetUniformLocation(prog, "uLightPos"), 2, lp);
    pglUniform3fv(pglGetUniformLocation(prog, "uLightColor"), 2, lc);
    pglActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    pglUniform1i(pglGetUniformLocation(prog, "uTex"), 0);
    pglBindVertexArray(vao);
    pglDrawElementsInstanced(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, (void *)0, 9);
}

int main(int argc, char **argv)
{
    if (!gt_window("gl33", "Portals GL - OpenGL 3.3 core")) return 1;
    /* a legacy context first, to reach wglCreateContextAttribsARB, as on Windows */
    HGLRC tmp = wglCreateContext(g_dc);
    if (!tmp || !wglMakeCurrent(g_dc, tmp)) { gt_log("FAIL legacy context"); return 1; }
    PFNWGLCREATECONTEXTATTRIBSARBPROC create = (PFNWGLCREATECONTEXTATTRIBSARBPROC)wglGetProcAddress("wglCreateContextAttribsARB");
    PFNWGLGETEXTENSIONSSTRINGARBPROC exts = (PFNWGLGETEXTENSIONSSTRINGARBPROC)wglGetProcAddress("wglGetExtensionsStringARB");
    if (!create) { gt_log("FAIL no wglCreateContextAttribsARB"); return 1; }
    gt_log("wgl extensions: %s", exts ? exts(g_dc) : "(none)");
    static const int attribs[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 3, WGL_CONTEXT_MINOR_VERSION_ARB, 3, WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
    HGLRC rc = create(g_dc, NULL, attribs);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(tmp);
    if (!rc || !wglMakeCurrent(g_dc, rc)) { gt_log("FAIL 3.3 core context"); return 1; }
    if (!load_gl()) return 1;
    GLint major = 0, minor = 0, profile = 0, next = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major); glGetIntegerv(GL_MINOR_VERSION, &minor); glGetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile); glGetIntegerv(GL_NUM_EXTENSIONS, &next);
    gt_log("context %d.%d core=%d glsl \"%s\" extensions=%d first=%s", major, minor, (profile & GL_CONTEXT_CORE_PROFILE_BIT) != 0,
           (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION), next, next ? (const char *)pglGetStringi(GL_EXTENSIONS, 0) : "");

    prog = build(vs_src, fs_src);
    bg_prog = build(bg_vs, bg_fs);
    /* a cube: 24 vertices of position, normal, uv */
    static const float nrm[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    float vb[24 * 8];
    unsigned short ib[36];
    for (int f = 0; f < 6; f++) {
        const float *n = nrm[f];
        float a[3] = { n[1], n[2], n[0] }, b[3] = { n[1] * a[2] - n[2] * a[1], n[2] * a[0] - n[0] * a[2], n[0] * a[1] - n[1] * a[0] };
        for (int k = 0; k < 4; k++) {
            float sa = (k == 1 || k == 2) ? 1.0f : -1.0f, sb = (k >= 2) ? 1.0f : -1.0f, *v = vb + (f * 4 + k) * 8;
            for (int i = 0; i < 3; i++) { v[i] = n[i] + sa * a[i] + sb * b[i]; v[3 + i] = n[i]; }
            v[6] = sa * 0.5f + 0.5f; v[7] = sb * 0.5f + 0.5f;
        }
        unsigned short o = (unsigned short)(f * 4), q[6] = { o, (unsigned short)(o + 1), (unsigned short)(o + 2), o, (unsigned short)(o + 2), (unsigned short)(o + 3) };
        memcpy(ib + f * 6, q, sizeof q);
    }
    float inst[9 * 4];
    for (int i = 0; i < 9; i++) { inst[i * 4] = ((float)(i % 3) - 1) * 2.1f; inst[i * 4 + 1] = 0.25f * sinf((float)i * 1.7f); inst[i * 4 + 2] = ((float)(i / 3) - 1) * 2.1f; inst[i * 4 + 3] = (float)i * 0.7f; }
    GLuint vbo[3];
    pglGenVertexArrays(1, &vao); pglBindVertexArray(vao);
    pglGenBuffers(3, vbo);
    pglBindBuffer(GL_ARRAY_BUFFER, vbo[0]); pglBufferData(GL_ARRAY_BUFFER, sizeof vb, vb, GL_STATIC_DRAW);
    pglVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 32, (void *)0); pglEnableVertexAttribArray(0);
    pglVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 32, (void *)12); pglEnableVertexAttribArray(1);
    pglVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 32, (void *)24); pglEnableVertexAttribArray(2);
    pglBindBuffer(GL_ARRAY_BUFFER, vbo[1]); pglBufferData(GL_ARRAY_BUFFER, sizeof inst, inst, GL_STATIC_DRAW);
    pglVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, 0, (void *)0); pglEnableVertexAttribArray(3); pglVertexAttribDivisor(3, 1);
    pglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, vbo[2]); pglBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof ib, ib, GL_STATIC_DRAW);
    pglGenVertexArrays(1, &bg_vao);
    /* texture: a rounded tile pattern */
    static unsigned char img[64 * 64 * 4];
    for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
        int cx = (x % 16) - 8, cy = (y % 16) - 8, d = cx * cx + cy * cy;
        unsigned char v = d < 30 ? 255 : d < 44 ? 150 : 205, *p = img + (y * 64 + x) * 4;
        p[0] = v; p[1] = v; p[2] = (unsigned char)(v - 20); p[3] = 255;
    }
    glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
    pglGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glEnable(GL_DEPTH_TEST); glEnable(GL_CULL_FACE);
    glClearColor(0, 0, 0, 1);
    gt_run(argc, argv, draw, resized);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    gt_log("exit");
    return 0;
}
