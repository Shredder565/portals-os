/*
 * common.h - what the Direct3D scene programs (d3d9scenes.c, d3d11scenes.c:
 * Windows programs run against our DLLs) and the OpenGL reference
 * (glref.c: built against Portals GL and against Mesa) share, so that both
 * sides draw exactly the same thing: matrices, the cube, the textures.
 *
 * Matrices are 16 floats that mean the same to both APIs: Direct3D reads
 * them as row-major for row vectors (v * M), OpenGL as column-major for
 * column vectors (M * v) - the same memory. Right-handed view space, the
 * camera looks along -z; only the projection's z range differs
 * (proj_d3d: [0, 1], proj_gl: [-1, 1]).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SW 256
#define SH 256

static void m_identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
/* r = a then b (Direct3D's a * b) */
static void m_mul(const float *a, const float *b, float *r)
{
    float t[16];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) t[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(r, t, sizeof t);
}
static void m_rot(float *m, float deg, float x, float y, float z)
{
    float a = deg * 3.14159265f / 180.0f, c = cosf(a), s = sinf(a), l = sqrtf(x * x + y * y + z * z), t = 1 - c;
    x /= l; y /= l; z /= l;
    m_identity(m);
    m[0] = t * x * x + c; m[1] = t * x * y + s * z; m[2] = t * x * z - s * y;
    m[4] = t * x * y - s * z; m[5] = t * y * y + c; m[6] = t * y * z + s * x;
    m[8] = t * x * z + s * y; m[9] = t * y * z - s * x; m[10] = t * z * z + c;
}
static void m_translate(float *m, float x, float y, float z) { m_identity(m); m[12] = x; m[13] = y; m[14] = z; }
static void m_scale(float *m, float x, float y, float z) { m_identity(m); m[0] = x; m[5] = y; m[10] = z; }
static void m_lookat(float *m, float ex, float ey, float ez, float cx, float cy, float cz)
{
    float f[3] = { cx - ex, cy - ey, cz - ez }, l = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    f[0] /= l; f[1] /= l; f[2] /= l;
    float s[3] = { f[1] * 0 - f[2] * 1, f[2] * 0 - f[0] * 0, f[0] * 1 - f[1] * 0 };          /* f x (0, 1, 0) */
    l = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
    s[0] /= l; s[1] /= l; s[2] /= l;
    float u[3] = { s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0] };
    m_identity(m);
    m[0] = s[0]; m[4] = s[1]; m[8] = s[2]; m[1] = u[0]; m[5] = u[1]; m[9] = u[2]; m[2] = -f[0]; m[6] = -f[1]; m[10] = -f[2];
    m[12] = -(s[0] * ex + s[1] * ey + s[2] * ez); m[13] = -(u[0] * ex + u[1] * ey + u[2] * ez); m[14] = f[0] * ex + f[1] * ey + f[2] * ez;
}
static void proj_common(float *m, float fovy, float aspect) { float f = 1.0f / tanf(fovy * 3.14159265f / 360.0f); memset(m, 0, 64); m[0] = f / aspect; m[5] = f; m[11] = -1; }
static void proj_gl(float *m, float fovy, float aspect, float zn, float zf) { proj_common(m, fovy, aspect); m[10] = (zf + zn) / (zn - zf); m[14] = 2 * zf * zn / (zn - zf); }
static void proj_d3d(float *m, float fovy, float aspect, float zn, float zf) { proj_common(m, fovy, aspect); m[10] = zf / (zn - zf); m[14] = zn * zf / (zn - zf); }

/* a cube of side 2: 24 vertices (position, normal, uv), 36 indices, counter-clockwise seen from outside */
typedef struct { float p[3], n[3], uv[2]; } cube_vertex;
static cube_vertex cube_v[24];
static unsigned short cube_i[36];
static void make_cube(void)
{
    static const float nrm[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
    for (int f = 0; f < 6; f++) {
        const float *n = nrm[f];
        float a[3] = { n[1], n[2], n[0] }, b[3] = { n[1] * a[2] - n[2] * a[1], n[2] * a[0] - n[0] * a[2], n[0] * a[1] - n[1] * a[0] };
        for (int k = 0; k < 4; k++) {
            float sa = (k == 1 || k == 2) ? 1.0f : -1.0f, sb = (k >= 2) ? 1.0f : -1.0f;
            cube_vertex *v = &cube_v[f * 4 + k];
            for (int i = 0; i < 3; i++) { v->p[i] = n[i] + sa * a[i] + sb * b[i]; v->n[i] = n[i]; }
            v->uv[0] = sa * 0.5f + 0.5f; v->uv[1] = sb * 0.5f + 0.5f;
        }
        unsigned short o = (unsigned short)(f * 4), q[6] = { o, (unsigned short)(o + 1), (unsigned short)(o + 2), o, (unsigned short)(o + 2), (unsigned short)(o + 3) };
        memcpy(cube_i + f * 6, q, sizeof q);
    }
}

/* textures as 0xAARRGGBB, row 0 first */
static unsigned tex_checker(int x, int y, int size)
{
    int c = ((x * 8 / size) ^ (y * 8 / size)) & 1, edge = x < 2 || y < 2 || x >= size - 2 || y >= size - 2;
    unsigned r = edge ? 40 : c ? 232 : 250, g = edge ? 25 : c ? 115 : 240, b = edge ? 15 : c ? 26 : 225;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}
static unsigned tex_dots(int x, int y, int size)        /* alpha: opaque discs on a transparent ground */
{
    int cx = (x % (size / 4)) - size / 8, cy = (y % (size / 4)) - size / 8, d = cx * cx + cy * cy, r = size / 10;
    unsigned a = d < r * r ? 255 : 40;
    return (a << 24) | ((unsigned)(60 + x * 190 / size) << 16) | ((unsigned)(200 - y * 150 / size) << 8) | 90u;
}
/* level `lv` of a texture: box-filtered from the function, the same numbers on every side */
static unsigned *tex_level(unsigned (*fn)(int, int, int), int size, int lv)
{
    unsigned *cur = malloc((size_t)size * size * 4);
    for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) cur[y * size + x] = fn(x, y, size);
    for (int l = 0; l < lv; l++) {
        int ns = size / 2;
        unsigned *n = malloc((size_t)ns * ns * 4);
        for (int y = 0; y < ns; y++) for (int x = 0; x < ns; x++) {
            unsigned o = 0;
            for (int s = 0; s < 32; s += 8) o |= ((((cur[2 * y * size + 2 * x] >> s) & 255) + ((cur[2 * y * size + 2 * x + 1] >> s) & 255) + ((cur[(2 * y + 1) * size + 2 * x] >> s) & 255) + ((cur[(2 * y + 1) * size + 2 * x + 1] >> s) & 255) + 2) / 4) << s;
            n[y * ns + x] = o;
        }
        free(cur); cur = n; size = ns;
    }
    return cur;
}

/* ---- S3TC blocks for the compressed-texture scenes: a small encoder (the Direct3D side uploads its blocks as
 * DXT1 / DXT5 = BC1 / BC3) and a decoder of our own here (the OpenGL side uploads the decoded pixels), so the
 * reference shares nothing with the decoder in the DLLs. kind: 1 = DXT1 (opaque, 8 bytes), 5 = DXT5 (16 bytes) ---- */
static unsigned bc_565(unsigned c) { return (((c >> 16) & 255) >> 3) << 11 | (((c >> 8) & 255) >> 2) << 5 | ((c & 255) >> 3); }
static void bc_palette(unsigned c0, unsigned c1, int four, unsigned pal[4][3])
{
    unsigned e[2] = { c0, c1 };
    for (int i = 0; i < 2; i++) {
        unsigned r = e[i] >> 11, g = (e[i] >> 5) & 63, b = e[i] & 31;
        pal[i][0] = (r << 3) | (r >> 2); pal[i][1] = (g << 2) | (g >> 4); pal[i][2] = (b << 3) | (b >> 2);
    }
    for (int k = 0; k < 3; k++) {
        if (four) { pal[2][k] = (2 * pal[0][k] + pal[1][k] + 1) / 3; pal[3][k] = (pal[0][k] + 2 * pal[1][k] + 1) / 3; }
        else { pal[2][k] = (pal[0][k] + pal[1][k]) / 2; pal[3][k] = 0; }
    }
}
static void bc_alpha_palette(unsigned a0, unsigned a1, unsigned pal[8])
{
    pal[0] = a0; pal[1] = a1;
    if (a0 > a1) for (unsigned i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * a0 + i * a1 + 3) / 7;
    else { for (unsigned i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * a0 + i * a1 + 2) / 5; pal[6] = 0; pal[7] = 255; }
}
static size_t bc_size(int size, int kind) { return (size_t)(size / 4) * (size / 4) * (kind == 1 ? 8 : 16); }
static unsigned char *bc_encode(unsigned (*fn)(int, int, int), int size, int kind)
{
    unsigned char *out = malloc(bc_size(size, kind)), *o = out;
    for (int by = 0; by < size; by += 4) for (int bx = 0; bx < size; bx += 4) {
        unsigned px[16], lo[4] = { 255, 255, 255, 255 }, hi[4] = { 0, 0, 0, 0 };
        for (int i = 0; i < 16; i++) {
            px[i] = fn(bx + (i & 3), by + (i >> 2), size);
            for (int k = 0; k < 4; k++) { unsigned v = (px[i] >> (k * 8)) & 255; if (v < lo[k]) lo[k] = v; if (v > hi[k]) hi[k] = v; }
        }
        if (kind == 5) {
            unsigned a0 = hi[3], a1 = lo[3], pal[8];
            unsigned long long bits = 0;
            if (a0 == a1) { if (a1 > 0) a1--; else a0++; }
            bc_alpha_palette(a0, a1, pal);
            for (int i = 0; i < 16; i++) {
                unsigned a = px[i] >> 24, best = 0, bd = 1000;
                for (unsigned k = 0; k < 8; k++) { unsigned d = a > pal[k] ? a - pal[k] : pal[k] - a; if (d < bd) { bd = d; best = k; } }
                bits |= (unsigned long long)best << (3 * i);
            }
            *o++ = (unsigned char)a0; *o++ = (unsigned char)a1;
            for (int i = 0; i < 6; i++) *o++ = (unsigned char)(bits >> (8 * i));
        }
        unsigned c0 = bc_565((hi[2] << 16) | (hi[1] << 8) | hi[0]), c1 = bc_565((lo[2] << 16) | (lo[1] << 8) | lo[0]), pal[4][3], idx = 0;
        if (c0 < c1) { unsigned t = c0; c0 = c1; c1 = t; }
        if (c0 == c1) { if (c1 > 0) c1--; else c0++; }      /* c0 > c1: the four-colour mode */
        bc_palette(c0, c1, 1, pal);
        for (int i = 0; i < 16; i++) {
            int r = (int)((px[i] >> 16) & 255), g = (int)((px[i] >> 8) & 255), b = (int)(px[i] & 255), best = 0, bd = 1 << 30;
            for (int k = 0; k < 4; k++) {
                int d = (r - (int)pal[k][0]) * (r - (int)pal[k][0]) + (g - (int)pal[k][1]) * (g - (int)pal[k][1]) + (b - (int)pal[k][2]) * (b - (int)pal[k][2]);
                if (d < bd) { bd = d; best = k; }
            }
            idx |= (unsigned)best << (2 * i);
        }
        *o++ = (unsigned char)c0; *o++ = (unsigned char)(c0 >> 8); *o++ = (unsigned char)c1; *o++ = (unsigned char)(c1 >> 8);
        for (int i = 0; i < 4; i++) *o++ = (unsigned char)(idx >> (8 * i));
    }
    return out;
}
static unsigned *bc_decode(const unsigned char *blocks, int size, int kind)
{
    unsigned *out = malloc((size_t)size * size * 4);
    for (int by = 0; by < size; by += 4) for (int bx = 0; bx < size; bx += 4) {
        const unsigned char *b = blocks + ((size_t)(by / 4) * (size / 4) + bx / 4) * (kind == 1 ? 8 : 16), *cb = kind == 1 ? b : b + 8;
        unsigned c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8), idx = cb[4] | (cb[5] << 8) | (cb[6] << 16) | ((unsigned)cb[7] << 24), pal[4][3], apal[8];
        unsigned long long abits = 0;
        bc_palette(c0, c1, kind != 1 || c0 > c1, pal);
        if (kind == 5) { bc_alpha_palette(b[0], b[1], apal); for (int i = 0; i < 6; i++) abits |= (unsigned long long)b[2 + i] << (8 * i); }
        for (int i = 0; i < 16; i++) {
            unsigned k = (idx >> (2 * i)) & 3, a = kind == 5 ? apal[(abits >> (3 * i)) & 7] : (kind == 1 && c0 <= c1 && k == 3) ? 0 : 255;
            out[(by + (i >> 2)) * size + bx + (i & 3)] = (a << 24) | (pal[k][0] << 16) | (pal[k][1] << 8) | pal[k][2];
        }
    }
    return out;
}

/* scene parameters both sides use */
static const float CLEAR_RGB[3] = { 0.10f, 0.07f, 0.05f };
static const float LIGHT_DIR[3] = { -0.4f, -0.6f, -0.7f };       /* the direction the light travels, world space */
static void scene_camera(float *view) { m_lookat(view, 2.2f, 1.8f, 3.5f, 0, 0, 0); }
static void scene_world(float *world, float t) { float a[16], b[16]; m_rot(a, 25.0f + t, 1, 0, 0); m_rot(b, 40.0f + 2 * t, 0, 1, 0); m_mul(a, b, world); }

/* the nine instances of the instancing scene */
static void instance_values(int i, float *ofs, unsigned char *col, float *size)
{
    ofs[0] = (float)(i % 3 - 1) * 1.3f; ofs[1] = (float)(i / 3 - 1) * 1.1f; ofs[2] = (float)(i % 2) * -0.8f;
    col[0] = (unsigned char)(80 + i * 19); col[1] = (unsigned char)(230 - i * 17); col[2] = (unsigned char)(60 + (i * 53) % 190); col[3] = 255;
    *size = 0.22f + 0.06f * (float)(i & 1) + 0.02f * (float)(i % 3);
}

/* rgb rows top first -> PPM */
static int write_ppm(const char *path, const unsigned char *rgb, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 0; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * h * 3, f);
    fclose(f);
    return 1;
}
