/*
 * glref11.h - the OpenGL twins of the Direct3D 11 scenes (d3d11scenes.c) and
 * of the compressed-texture scene of Direct3D 9, included into glref.c.
 *
 * What differs between the APIs and how the twins account for it:
 *   - clip space z: Direct3D [0, w], OpenGL [-w, w]: a clip-space z of the
 *     Direct3D scene is 2z - 1 here; projections come from proj_gl;
 *   - Direct3D 10+ has pixel centres at .5 like OpenGL: no half-pixel shift
 *     (half_pixel = 0), unlike the Direct3D 9 twins;
 *   - window coordinates: Direct3D's y runs down (viewports, scissor
 *     rectangles, copy boxes are converted), and a render target's v = 0 is
 *     its top row, OpenGL's t = 0 its bottom row (t = 1 - v on such quads);
 *   - compressed textures: the Direct3D side uploads BC1 / BC3 (DXT1 / DXT5)
 *     blocks, this side the pixels common.h's own decoder gets from them.
 */
static void cquad(float x0, float y0, float x1, float y1, float z, unsigned c0, unsigned c1)
{
    #define COL(c) glColor4ub((GLubyte)((c) >> 16), (GLubyte)((c) >> 8), (GLubyte)(c), (GLubyte)((c) >> 24))
    z = 2 * z - 1;
    glBegin(GL_TRIANGLE_STRIP);
    COL(c0); glVertex3f(x0, y1, z); COL(c1); glVertex3f(x1, y1, z); COL(c0); glVertex3f(x0, y0, z); COL(c1); glVertex3f(x1, y0, z);
    glEnd();
    #undef COL
}
static void identity_matrices(void) { glMatrixMode(GL_PROJECTION); glLoadIdentity(); glMatrixMode(GL_MODELVIEW); glLoadIdentity(); }

static void scene_d11_triangle(void)
{
    half_pixel = 0;
    begin();
    identity_matrices();
    glDisable(GL_CULL_FACE); glDepthFunc(GL_LESS);
    static const float p[6][3] = { { -0.8f, -0.7f, 0.5f }, { 0.1f, 0.8f, 0.5f }, { 0.7f, -0.5f, 0.5f }, { -0.6f, 0.6f, 0.2f }, { 0.9f, 0.5f, 0.8f }, { 0.0f, -0.9f, 0.8f } };
    static const unsigned char c[6][4] = { { 255, 30, 30, 255 }, { 30, 255, 30, 255 }, { 30, 30, 255, 255 }, { 250, 230, 40, 255 }, { 250, 230, 40, 255 }, { 40, 230, 250, 255 } };
    glBegin(GL_TRIANGLES);
    for (int i = 0; i < 6; i++) { glColor4ubv(c[i]); glVertex3f(p[i][0], p[i][1], 2 * p[i][2] - 1); }
    glEnd();
    glViewport(160, SH - 16 - 64, 80, 64);
    cquad(-1, -1, 1, 1, 0.1f, ARGB(255, 200, 60, 200), ARGB(255, 60, 200, 60));
    glViewport(0, 0, SW, SH);
    glEnable(GL_SCISSOR_TEST); glScissor(20, SH - 240, 100, 60);
    cquad(-1, -1, 1, 1, 0.05f, ARGB(255, 240, 240, 240), ARGB(255, 40, 80, 160));
    glDisable(GL_SCISSOR_TEST);
}

static void scene_d11_cube(void) { half_pixel = 0; begin(); shader_cube(0, 1.0f, 0.9f, 0.8f); }

static const char *inst_vs =
    "#version 120\n"
    "attribute vec3 aPos; attribute vec3 aNrm;\n"
    "uniform mat4 uVP; uniform mat4 uWorld; uniform vec3 uOfs; uniform vec4 uCol; uniform float uSize;\n"
    "varying vec3 vNrm; varying vec4 vCol;\n"
    "void main() { vec4 w = uWorld * vec4(aPos * uSize, 1.0); w.xyz += uOfs; gl_Position = uVP * w; vNrm = (uWorld * vec4(aNrm, 0.0)).xyz; vCol = uCol; }\n";
static const char *inst_fs =
    "#version 120\n"
    "varying vec3 vNrm; varying vec4 vCol; uniform vec4 uLight;\n"
    "void main() { float d = clamp(dot(normalize(vNrm), -normalize(uLight.xyz)), 0.0, 1.0); gl_FragColor = vec4(vCol.rgb * (0.25 + 0.75 * d), vCol.a); }\n";
static void scene_d11_instanced(void)
{
    half_pixel = 0;
    begin();
    glDepthFunc(GL_LESS);
    GLuint p = build(inst_vs, inst_fs);
    float world[16], view[16], proj[16], vp[16];
    scene_world(world, 20); m_lookat(view, 0.6f, 1.0f, 5.5f, 0, 0, 0); proj_gl(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    m_mul(view, proj, vp);
    glUseProgram(p);
    glUniformMatrix4fv(glGetUniformLocation(p, "uVP"), 1, GL_FALSE, vp); glUniformMatrix4fv(glGetUniformLocation(p, "uWorld"), 1, GL_FALSE, world);
    glUniform4f(glGetUniformLocation(p, "uLight"), LIGHT_DIR[0], LIGHT_DIR[1], LIGHT_DIR[2], 0);
    glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(cube_vertex), cube_v[0].p); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(cube_vertex), cube_v[0].n);
    for (int i = 0; i < 9; i++) {
        float ofs[3], size; unsigned char col[4];
        instance_values(i, ofs, col, &size);
        glUniform3f(glGetUniformLocation(p, "uOfs"), ofs[0], ofs[1], ofs[2]); glUniform1f(glGetUniformLocation(p, "uSize"), size);
        glUniform4f(glGetUniformLocation(p, "uCol"), col[0] / 255.0f, col[1] / 255.0f, col[2] / 255.0f, col[3] / 255.0f);
        glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, cube_i);
    }
    glDisableVertexAttribArray(0); glDisableVertexAttribArray(1);
    glUseProgram(0);
}

static void scene_d11_blend(void)
{
    half_pixel = 0;
    begin();
    identity_matrices();
    glDisable(GL_CULL_FACE); glDisable(GL_DEPTH_TEST);
    cquad(-0.875f, 0.125f, 0.875f, 0.875f, 0.5f, ARGB(255, 30, 60, 200), ARGB(255, 220, 200, 40));
    glEnable(GL_BLEND); glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    cquad(-0.5f, -0.125f, 0.5f, 0.625f, 0.5f, ARGB(128, 255, 40, 40), ARGB(200, 40, 255, 80));
    glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
    cquad(0.25f, 0.375f, 0.75f, 0.75f, 0.5f, ARGB(255, 60, 60, 60), ARGB(255, 120, 0, 120));
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    cquad(-0.75f, 0.5f, -0.25f, 0.8125f, 0.5f, ARGB(255, 255, 255, 255), ARGB(255, 0, 0, 0));
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL);
    cquad(-0.875f, -0.875f, -0.25f, -0.25f, 0.25f, ARGB(255, 240, 120, 30), ARGB(255, 240, 220, 30));
    cquad(-0.625f, -0.75f, 0.0f, -0.375f, 0.75f, ARGB(255, 40, 200, 220), ARGB(255, 40, 80, 220));
    cquad(-0.8125f, -0.8125f, -0.5f, -0.625f, 0.25f, ARGB(255, 250, 250, 250), ARGB(255, 120, 120, 120));
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST); glStencilFunc(GL_ALWAYS, 3, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    cquad(0.25f, -0.75f, 0.75f, -0.25f, 0.5f, 0, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); glStencilFunc(GL_EQUAL, 3, 0xFF); glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    cquad(0.0f, -0.875f, 0.5f, -0.5f, 0.5f, ARGB(255, 250, 250, 250), ARGB(255, 90, 200, 250));
    cquad(0.5f, -0.5f, 0.9375f, -0.125f, 0.5f, ARGB(255, 250, 90, 160), ARGB(255, 250, 220, 90));
    glDisable(GL_STENCIL_TEST);
}

/* a textured quad as d3d11scenes.c's tquad: white on the left, c_right on the right; flip: the texture is a render target */
static void tquad(float x0, float y0, float x1, float y1, unsigned c_right, int flip)
{
    float t0 = flip ? 1.0f : 0.0f, t1 = flip ? 0.0f : 1.0f;
    glBegin(GL_TRIANGLE_STRIP);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, t0); glVertex3f(x0, y1, -1);
    glColor4ub((GLubyte)(c_right >> 16), (GLubyte)(c_right >> 8), (GLubyte)c_right, 255); glTexCoord2f(1, t0); glVertex3f(x1, y1, -1);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, t1); glVertex3f(x0, y0, -1);
    glColor4ub((GLubyte)(c_right >> 16), (GLubyte)(c_right >> 8), (GLubyte)c_right, 255); glTexCoord2f(1, t1); glVertex3f(x1, y0, -1);
    glEnd();
}
static void scene_d11_rt(void)
{
    GLuint fbo, rt, rb;
    half_pixel = 0;
    glGenTextures(1, &rt); glBindTexture(GL_TEXTURE_2D, rt);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb); glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 128, 128);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "glref: framebuffer incomplete\n"); failures++; }
    glViewport(0, 0, 128, 128);
    glClearColor(20 / 255.0f, 50 / 255.0f, 90 / 255.0f, 1); glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glEnable(GL_CULL_FACE);
    shader_cube(70, 1.0f, 0.9f, 0.8f);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, SW, SH);
    begin();
    glDisable(GL_CULL_FACE);
    float world[16], view[16], proj[16];
    m_rot(world, -35, 0, 1, 0); m_lookat(view, 0, 0.4f, 3.2f, 0, 0, 0); proj_gl(proj, 45.0f, 1.0f, 1.0f, 50.0f);
    load_projection(proj); glLoadMatrixf(view); glMultMatrixf(world);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, rt); glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    /* the quad sits at z = 0 in its own space: tquad's -1 is for clip-space quads */
    glBegin(GL_TRIANGLE_STRIP);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, 1); glVertex3f(-1, 1, 0);
    glColor4ub(192, 255, 192, 255); glTexCoord2f(1, 1); glVertex3f(1, 1, 0);
    glColor4ub(255, 255, 255, 255); glTexCoord2f(0, 0); glVertex3f(-1, -1, 0);
    glColor4ub(192, 255, 192, 255); glTexCoord2f(1, 0); glVertex3f(1, -1, 0);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glBlitFramebuffer(16, 128 - 88, 88, 128 - 16, 176, SH - 8 - 72, 248, SH - 8, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

static GLuint pixels_texture(const unsigned *px, int size, int linear)
{
    GLuint t;
    unsigned char *rgba = malloc((size_t)size * size * 4);
    for (int i = 0; i < size * size; i++) { rgba[i * 4] = (unsigned char)(px[i] >> 16); rgba[i * 4 + 1] = (unsigned char)(px[i] >> 8); rgba[i * 4 + 2] = (unsigned char)px[i]; rgba[i * 4 + 3] = (unsigned char)(px[i] >> 24); }
    glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    free(rgba);
    return t;
}
static GLuint decoded_texture(unsigned (*fn)(int, int, int), int size, int kind, int linear)
{
    unsigned char *blocks = bc_encode(fn, size, kind);
    unsigned *px = bc_decode(blocks, size, kind);
    GLuint t = pixels_texture(px, size, linear);
    free(blocks); free(px);
    return t;
}
static void scene_d11_bc(void)
{
    half_pixel = 0;
    begin();
    identity_matrices();
    glDisable(GL_CULL_FACE); glDisable(GL_DEPTH_TEST);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    unsigned a8[32 * 32], r8[32 * 32];
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) { unsigned a = tex_dots(x, y, 32) >> 24; a8[y * 32 + x] = a << 24; r8[y * 32 + x] = 0xFF000000u | (a << 16); }
    decoded_texture(tex_checker, 64, 1, 1);
    tquad(-0.9375f, 0.0625f, -0.0625f, 0.9375f, 0xFFFFFF, 0);
    glEnable(GL_BLEND); glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    decoded_texture(tex_dots, 64, 5, 1);
    tquad(-0.5f, -0.5f, 0.5f, 0.5f, 0xFFFFFF, 0);
    pixels_texture(a8, 32, 0);
    tquad(0.125f, 0.125f, 0.875f, 0.875f, 0xFFFFFF, 0);
    glDisable(GL_BLEND);
    pixels_texture(r8, 32, 0);
    tquad(-0.875f, -0.9375f, -0.125f, -0.4375f, 0xFFFFFF, 0);
    glDisable(GL_TEXTURE_2D);
}

/* Direct3D 9: DXT1 and DXT5 textures on pre-transformed quads (the twin of d3d9scenes.c's ff_dxt) */
static void scene_ff_dxt(void)
{
    half_pixel = 1;
    begin();
    glDisable(GL_CULL_FACE); glDisable(GL_DEPTH_TEST); glDisable(GL_LIGHTING);
    /* Direct3D 9 screen coordinates: pixel centres at integers, y down (as in ff_states) */
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, SW, SH, 0, -1, 1); glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glTranslatef(0.5f, 0.5f, 0);
    quad_tl(16, 16, 240, 240, ARGB(255, 60, 90, 160), ARGB(255, 160, 90, 60));       /* the ground, untextured */
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    decoded_texture(tex_checker, 64, 1, 1);
    quad_tl(24, 24, 152, 152, 0xFFFFFFFF, 0xFFFFFFFF);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    decoded_texture(tex_dots, 64, 5, 1);
    quad_tl(96, 96, 232, 232, 0xFFFFFFFF, 0xFFFFC0C0);
    glDisable(GL_BLEND);
    glDisable(GL_TEXTURE_2D);
}
