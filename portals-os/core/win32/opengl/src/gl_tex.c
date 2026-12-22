/*
 * gl_tex.c - texture objects and pixel rectangles: glTexImage / SubImage /
 * CopyTexImage, parameters, mipmap generation, texture completeness, and
 * the conversion between client pixel formats and the driver's BGRA8 /
 * D24S8 images (also used by glReadPixels, glDrawPixels, glGetTexImage).
 */
#include "gl_ctx.h"

/* ==== pixel formats ====================================================== */
GLenum pgl_base_format(GLenum f)
{
    switch (f) {
    case 1: case GL_LUMINANCE: case GL_LUMINANCE4: case GL_LUMINANCE8: case GL_LUMINANCE12: case GL_LUMINANCE16: case GL_SLUMINANCE: case GL_SLUMINANCE8:
    case GL_COMPRESSED_LUMINANCE: return GL_LUMINANCE;
    case 2: case GL_LUMINANCE_ALPHA: case GL_LUMINANCE4_ALPHA4: case GL_LUMINANCE6_ALPHA2: case GL_LUMINANCE8_ALPHA8: case GL_LUMINANCE12_ALPHA4:
    case GL_LUMINANCE12_ALPHA12: case GL_LUMINANCE16_ALPHA16: case GL_SLUMINANCE_ALPHA: case GL_SLUMINANCE8_ALPHA8: case GL_COMPRESSED_LUMINANCE_ALPHA: return GL_LUMINANCE_ALPHA;
    case GL_ALPHA: case GL_ALPHA4: case GL_ALPHA8: case GL_ALPHA12: case GL_ALPHA16: case GL_COMPRESSED_ALPHA: return GL_ALPHA;
    case GL_INTENSITY: case GL_INTENSITY4: case GL_INTENSITY8: case GL_INTENSITY12: case GL_INTENSITY16: case GL_COMPRESSED_INTENSITY: return GL_INTENSITY;
    case 3: case GL_RGB: case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5: case GL_RGB8: case GL_RGB10: case GL_RGB12: case GL_RGB16: case GL_SRGB: case GL_SRGB8:
    case GL_COMPRESSED_RGB: case GL_RGB16F: case GL_RGB32F: case GL_R11F_G11F_B10F: case GL_RGB9_E5: case GL_BGR: case GL_RGB565: case GL_COMPRESSED_SRGB: return GL_RGB;
    case 4: case GL_RGBA: case GL_RGBA2: case GL_RGBA4: case GL_RGB5_A1: case GL_RGBA8: case GL_RGB10_A2: case GL_RGBA12: case GL_RGBA16: case GL_SRGB_ALPHA:
    case GL_SRGB8_ALPHA8: case GL_COMPRESSED_RGBA: case GL_RGBA16F: case GL_RGBA32F: case GL_BGRA: case GL_COMPRESSED_SRGB_ALPHA: return GL_RGBA;
    case GL_RED: case GL_R8: case GL_R16: case GL_R16F: case GL_R32F: case GL_COMPRESSED_RED: return GL_RED;
    case GL_RG: case GL_RG8: case GL_RG16: case GL_RG16F: case GL_RG32F: case GL_COMPRESSED_RG: return GL_RG;
    case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32: case GL_DEPTH_COMPONENT32F: return GL_DEPTH_COMPONENT;
    case GL_DEPTH_STENCIL: case GL_DEPTH24_STENCIL8: case GL_DEPTH32F_STENCIL8: return GL_DEPTH_STENCIL;
    case GL_STENCIL_INDEX: case GL_STENCIL_INDEX8: case GL_STENCIL_INDEX1: case GL_STENCIL_INDEX4: case GL_STENCIL_INDEX16: return GL_STENCIL_INDEX;
    }
    return 0;
}

static int format_comps(GLenum f)
{
    switch (f) {
    case GL_RED: case GL_GREEN: case GL_BLUE: case GL_ALPHA: case GL_LUMINANCE: case GL_INTENSITY: case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX:
    case GL_COLOR_INDEX: case GL_RED_INTEGER: return 1;
    case GL_LUMINANCE_ALPHA: case GL_RG: case GL_DEPTH_STENCIL: case GL_RG_INTEGER: return 2;
    case GL_RGB: case GL_BGR: case GL_RGB_INTEGER: case GL_BGR_INTEGER: return 3;
    case GL_RGBA: case GL_BGRA: case GL_RGBA_INTEGER: case GL_BGRA_INTEGER: case GL_ABGR_EXT: return 4;
    }
    return 0;
}
static int packed_type(GLenum t)
{
    switch (t) {
    case GL_UNSIGNED_BYTE_3_3_2: case GL_UNSIGNED_BYTE_2_3_3_REV: return 1;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_5_6_5_REV: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_4_4_4_4_REV:
    case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_1_5_5_5_REV: return 2;
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV: case GL_UNSIGNED_INT_10_10_10_2: case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_24_8: return 4;
    }
    return 0;
}
static int type_bytes(GLenum t)
{
    switch (t) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: return 1;
    case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_HALF_FLOAT: return 2;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: return 4;
    }
    return 0;
}
static int pixel_bytes(GLenum format, GLenum type)
{
    int p = packed_type(type);
    if (p) return p;
    return format_comps(format) * type_bytes(type);
}
static size_t row_stride(const gl_pixelstore *ps, int w, int bpp)
{
    int rl = ps->row_length > 0 ? ps->row_length : w;
    size_t s = (size_t)rl * (size_t)bpp;
    int al = ps->alignment > 0 ? ps->alignment : 4;
    return (s + (size_t)al - 1) / (size_t)al * (size_t)al;
}

static float half_to_float(u16 h)
{
    int e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? (float)m * (1.0f / 16777216.0f) : e == 31 ? 65504.0f : (float)(m | 1024) * pgl_exp2((float)(e - 25));
    return (h & 0x8000) ? -v : v;
}

static inline u32 base_map(GLenum base, u32 r, u32 g, u32 b, u32 a)
{
    switch (base) {
    case GL_RGB: a = 255; break;
    case GL_ALPHA: r = g = b = 0; break;
    case GL_LUMINANCE: g = b = r; a = 255; break;
    case GL_LUMINANCE_ALPHA: g = b = r; break;
    case GL_INTENSITY: g = b = a = r; break;
    case GL_RED: g = b = 0; a = 255; break;
    case GL_RG: b = 0; a = 255; break;
    }
    return a << 24 | r << 16 | g << 8 | b;
}

/* client pixels -> u32 image rows (row 0 first). Returns 0 for an unsupported format / type pair. */
int pgl_unpack_pixels(const gl_pixelstore *ps, int w, int h, GLenum format, GLenum type, const void *srcv, GLenum base, int depth_fmt, u32 *dst)
{
    int bpp = pixel_bytes(format, type), nc = format_comps(format);
    if (!bpp || !nc) return 0;
    size_t stride = row_stride(ps, w, bpp);
    const u8 *src = (const u8 *)srcv + (size_t)ps->skip_rows * stride + (size_t)ps->skip_pixels * (size_t)bpp;
    for (int y = 0; y < h; y++) {
        const u8 *p = src + (size_t)y * stride;
        u32 *o = dst + (size_t)y * w;
        if (depth_fmt) {
            for (int x = 0; x < w; x++, p += bpp) {
                u32 d = 0, s = 0;
                if (type == GL_UNSIGNED_INT_24_8) { u32 v; memcpy(&v, p, 4); d = v >> 8; s = v & 255; }
                else if (type == GL_UNSIGNED_INT) { u32 v; memcpy(&v, p, 4); d = v >> 8; }
                else if (type == GL_UNSIGNED_SHORT) { u16 v; memcpy(&v, p, 2); d = ((u32)v << 8) | (v >> 8); }
                else if (type == GL_UNSIGNED_BYTE) { d = (u32)p[0] * 0x010101u; }
                else if (type == GL_FLOAT) { float f; memcpy(&f, p, 4); d = pgl_z24(f); }
                else return 0;
                o[x] = d << 8 | s;
            }
            continue;
        }
        if (type == GL_UNSIGNED_BYTE) {
            switch (format) {
            case GL_RGBA: for (int x = 0; x < w; x++, p += 4) o[x] = base_map(base, p[0], p[1], p[2], p[3]); break;
            case GL_BGRA: for (int x = 0; x < w; x++, p += 4) o[x] = base_map(base, p[2], p[1], p[0], p[3]); break;
            case GL_RGB: for (int x = 0; x < w; x++, p += 3) o[x] = base_map(base, p[0], p[1], p[2], 255); break;
            case GL_BGR: for (int x = 0; x < w; x++, p += 3) o[x] = base_map(base, p[2], p[1], p[0], 255); break;
            case GL_LUMINANCE: for (int x = 0; x < w; x++, p++) o[x] = base_map(base, p[0], p[0], p[0], 255); break;
            case GL_LUMINANCE_ALPHA: for (int x = 0; x < w; x++, p += 2) o[x] = base_map(base, p[0], p[0], p[0], p[1]); break;
            case GL_ALPHA: for (int x = 0; x < w; x++, p++) o[x] = base_map(base, 0, 0, 0, p[0]); break;
            case GL_RED: for (int x = 0; x < w; x++, p++) o[x] = base_map(base, p[0], 0, 0, 255); break;
            case GL_RG: for (int x = 0; x < w; x++, p += 2) o[x] = base_map(base, p[0], p[1], 0, 255); break;
            case GL_INTENSITY: for (int x = 0; x < w; x++, p++) o[x] = base_map(base, p[0], p[0], p[0], p[0]); break;
            default: return 0;
            }
            continue;
        }
        for (int x = 0; x < w; x++, p += bpp) {
            float c[4] = { 0, 0, 0, 1 };
            if (packed_type(type)) {
                u32 v = 0;
                if (bpp == 1) v = p[0]; else if (bpp == 2) { u16 t; memcpy(&t, p, 2); v = t; } else memcpy(&v, p, 4);
                switch (type) {
                case GL_UNSIGNED_SHORT_5_6_5: c[0] = (float)(v >> 11) / 31.0f; c[1] = (float)((v >> 5) & 63) / 63.0f; c[2] = (float)(v & 31) / 31.0f; break;
                case GL_UNSIGNED_SHORT_5_6_5_REV: c[2] = (float)(v >> 11) / 31.0f; c[1] = (float)((v >> 5) & 63) / 63.0f; c[0] = (float)(v & 31) / 31.0f; break;
                case GL_UNSIGNED_SHORT_4_4_4_4: c[0] = (float)(v >> 12) / 15.0f; c[1] = (float)((v >> 8) & 15) / 15.0f; c[2] = (float)((v >> 4) & 15) / 15.0f; c[3] = (float)(v & 15) / 15.0f; break;
                case GL_UNSIGNED_SHORT_4_4_4_4_REV: c[3] = (float)(v >> 12) / 15.0f; c[2] = (float)((v >> 8) & 15) / 15.0f; c[1] = (float)((v >> 4) & 15) / 15.0f; c[0] = (float)(v & 15) / 15.0f; break;
                case GL_UNSIGNED_SHORT_5_5_5_1: c[0] = (float)(v >> 11) / 31.0f; c[1] = (float)((v >> 6) & 31) / 31.0f; c[2] = (float)((v >> 1) & 31) / 31.0f; c[3] = (float)(v & 1); break;
                case GL_UNSIGNED_SHORT_1_5_5_5_REV: c[3] = (float)(v >> 15); c[2] = (float)((v >> 10) & 31) / 31.0f; c[1] = (float)((v >> 5) & 31) / 31.0f; c[0] = (float)(v & 31) / 31.0f; break;
                case GL_UNSIGNED_INT_8_8_8_8: c[0] = (float)(v >> 24) / 255.0f; c[1] = (float)((v >> 16) & 255) / 255.0f; c[2] = (float)((v >> 8) & 255) / 255.0f; c[3] = (float)(v & 255) / 255.0f; break;
                case GL_UNSIGNED_INT_8_8_8_8_REV: c[3] = (float)(v >> 24) / 255.0f; c[2] = (float)((v >> 16) & 255) / 255.0f; c[1] = (float)((v >> 8) & 255) / 255.0f; c[0] = (float)(v & 255) / 255.0f; break;
                default: return 0;
                }
                if (format == GL_BGRA || format == GL_BGR) { float t = c[0]; c[0] = c[2]; c[2] = t; }
            } else {
                float in[4] = { 0, 0, 0, 1 };
                for (int k = 0; k < nc; k++) {
                    const u8 *q = p + k * (bpp / nc);
                    switch (type) {
                    case GL_BYTE: in[k] = pgl_max((float)(s8)q[0] / 127.0f, -1.0f); break;
                    case GL_UNSIGNED_SHORT: { u16 v; memcpy(&v, q, 2); in[k] = (float)v / 65535.0f; break; }
                    case GL_SHORT: { s16 v; memcpy(&v, q, 2); in[k] = pgl_max((float)v / 32767.0f, -1.0f); break; }
                    case GL_UNSIGNED_INT: { u32 v; memcpy(&v, q, 4); in[k] = (float)((double)v / 4294967295.0); break; }
                    case GL_INT: { s32 v; memcpy(&v, q, 4); in[k] = (float)((double)v / 2147483647.0); break; }
                    case GL_FLOAT: memcpy(&in[k], q, 4); break;
                    case GL_HALF_FLOAT: { u16 v; memcpy(&v, q, 2); in[k] = half_to_float(v); break; }
                    default: return 0;
                    }
                }
                switch (format) {
                case GL_RGBA: case GL_RGB: case GL_RG: case GL_RED: memcpy(c, in, sizeof c); if (nc < 4) c[3] = 1; if (nc < 3) c[2] = 0; if (nc < 2) c[1] = 0; break;
                case GL_BGRA: case GL_BGR: c[0] = in[2]; c[1] = in[1]; c[2] = in[0]; c[3] = nc == 4 ? in[3] : 1; break;
                case GL_LUMINANCE: case GL_INTENSITY: c[0] = c[1] = c[2] = in[0]; c[3] = format == GL_INTENSITY ? in[0] : 1; break;
                case GL_LUMINANCE_ALPHA: c[0] = c[1] = c[2] = in[0]; c[3] = in[1]; break;
                case GL_ALPHA: c[0] = c[1] = c[2] = 0; c[3] = in[0]; break;
                default: return 0;
                }
            }
            o[x] = base_map(base, pgl_unorm8(c[0]), pgl_unorm8(c[1]), pgl_unorm8(c[2]), pgl_unorm8(c[3]));
        }
    }
    return 1;
}

/* u32 image rows -> client pixels */
int pgl_pack_pixels(const gl_pixelstore *ps, int w, int h, GLenum format, GLenum type, const u32 *src, int src_is_depth, void *dstv)
{
    int bpp = pixel_bytes(format, type), nc = format_comps(format);
    if (!bpp || !nc) return 0;
    size_t stride = row_stride(ps, w, bpp);
    u8 *dst = (u8 *)dstv + (size_t)ps->skip_rows * stride + (size_t)ps->skip_pixels * (size_t)bpp;
    for (int y = 0; y < h; y++) {
        u8 *p = dst + (size_t)y * stride;
        const u32 *s = src + (size_t)y * w;
        if (src_is_depth) {
            for (int x = 0; x < w; x++, p += bpp) {
                u32 d = s[x] >> 8, st = s[x] & 255;
                if (format == GL_STENCIL_INDEX) {
                    if (type == GL_UNSIGNED_BYTE) p[0] = (u8)st; else if (type == GL_UNSIGNED_INT || type == GL_INT) memcpy(p, &st, 4);
                    else if (type == GL_FLOAT) { float f = (float)st; memcpy(p, &f, 4); } else if (type == GL_UNSIGNED_SHORT) { u16 v = (u16)st; memcpy(p, &v, 2); } else return 0;
                } else if (format == GL_DEPTH_STENCIL) { if (type != GL_UNSIGNED_INT_24_8) return 0; memcpy(p, &s[x], 4); }
                else {
                    if (type == GL_FLOAT) { float f = (float)d * (1.0f / 16777215.0f); memcpy(p, &f, 4); }
                    else if (type == GL_UNSIGNED_INT) { u32 v = d << 8 | d >> 16; memcpy(p, &v, 4); }
                    else if (type == GL_UNSIGNED_SHORT) { u16 v = (u16)(d >> 8); memcpy(p, &v, 2); }
                    else if (type == GL_UNSIGNED_BYTE) p[0] = (u8)(d >> 16);
                    else return 0;
                }
            }
            continue;
        }
        if (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT_8_8_8_8_REV || type == GL_UNSIGNED_INT_8_8_8_8) {
            int rev = type == GL_UNSIGNED_INT_8_8_8_8;
            for (int x = 0; x < w; x++, p += bpp) {
                u32 v = s[x];
                u8 r = (u8)(v >> 16), g = (u8)(v >> 8), b = (u8)v, a = (u8)(v >> 24);
                u8 q[4];
                switch (format) {
                case GL_RGBA: q[0] = r; q[1] = g; q[2] = b; q[3] = a; break;
                case GL_BGRA: q[0] = b; q[1] = g; q[2] = r; q[3] = a; break;
                case GL_RGB: q[0] = r; q[1] = g; q[2] = b; break;
                case GL_BGR: q[0] = b; q[1] = g; q[2] = r; break;
                case GL_RED: case GL_LUMINANCE: q[0] = r; break;
                case GL_GREEN: q[0] = g; break;
                case GL_BLUE: q[0] = b; break;
                case GL_ALPHA: q[0] = a; break;
                case GL_LUMINANCE_ALPHA: q[0] = r; q[1] = a; break;
                case GL_RG: q[0] = r; q[1] = g; break;
                default: return 0;
                }
                if (rev && nc == 4) { p[0] = q[3]; p[1] = q[2]; p[2] = q[1]; p[3] = q[0]; }
                else memcpy(p, q, (size_t)nc);
            }
            continue;
        }
        for (int x = 0; x < w; x++, p += bpp) {
            u32 v = s[x];
            float r = (float)((v >> 16) & 255) / 255.0f, g = (float)((v >> 8) & 255) / 255.0f, b = (float)(v & 255) / 255.0f, a = (float)(v >> 24) / 255.0f;
            float q[4] = { 0, 0, 0, 0 };
            switch (format) {
            case GL_RGBA: q[0] = r; q[1] = g; q[2] = b; q[3] = a; break;
            case GL_BGRA: q[0] = b; q[1] = g; q[2] = r; q[3] = a; break;
            case GL_RGB: q[0] = r; q[1] = g; q[2] = b; break;
            case GL_BGR: q[0] = b; q[1] = g; q[2] = r; break;
            case GL_RED: case GL_LUMINANCE: q[0] = r; break;
            case GL_GREEN: q[0] = g; break;
            case GL_BLUE: q[0] = b; break;
            case GL_ALPHA: q[0] = a; break;
            case GL_LUMINANCE_ALPHA: q[0] = r; q[1] = a; break;
            case GL_RG: q[0] = r; q[1] = g; break;
            default: return 0;
            }
            if (type == GL_UNSIGNED_SHORT_5_6_5 && nc == 3) { u16 o = (u16)((u32)(q[0] * 31.0f + 0.5f) << 11 | (u32)(q[1] * 63.0f + 0.5f) << 5 | (u32)(q[2] * 31.0f + 0.5f)); memcpy(p, &o, 2); continue; }
            for (int k = 0; k < nc; k++) {
                u8 *o = p + k * (bpp / nc);
                switch (type) {
                case GL_FLOAT: memcpy(o, &q[k], 4); break;
                case GL_UNSIGNED_SHORT: { u16 t = (u16)(q[k] * 65535.0f + 0.5f); memcpy(o, &t, 2); break; }
                case GL_SHORT: { s16 t = (s16)(q[k] * 32767.0f); memcpy(o, &t, 2); break; }
                case GL_UNSIGNED_INT: { u32 t = (u32)((double)q[k] * 4294967295.0); memcpy(o, &t, 4); break; }
                case GL_INT: { s32 t = (s32)((double)q[k] * 2147483647.0); memcpy(o, &t, 4); break; }
                case GL_BYTE: o[0] = (u8)(s8)(q[k] * 127.0f); break;
                default: return 0;
                }
            }
        }
    }
    return 1;
}

PGLAPI void glPixelStorei(GLenum pname, GLint v)
{
    CTX_OR_RETURN();
    switch (pname) {
    case GL_PACK_ALIGNMENT: if (v == 1 || v == 2 || v == 4 || v == 8) C->pack.alignment = v; else pgl_error(GL_INVALID_VALUE); break;
    case GL_UNPACK_ALIGNMENT: if (v == 1 || v == 2 || v == 4 || v == 8) C->unpack.alignment = v; else pgl_error(GL_INVALID_VALUE); break;
    case GL_PACK_ROW_LENGTH: C->pack.row_length = v; break;
    case GL_UNPACK_ROW_LENGTH: C->unpack.row_length = v; break;
    case GL_PACK_SKIP_ROWS: C->pack.skip_rows = v; break;
    case GL_UNPACK_SKIP_ROWS: C->unpack.skip_rows = v; break;
    case GL_PACK_SKIP_PIXELS: C->pack.skip_pixels = v; break;
    case GL_UNPACK_SKIP_PIXELS: C->unpack.skip_pixels = v; break;
    case GL_PACK_SWAP_BYTES: case GL_UNPACK_SWAP_BYTES: case GL_PACK_LSB_FIRST: case GL_UNPACK_LSB_FIRST: case GL_PACK_IMAGE_HEIGHT:
    case GL_UNPACK_IMAGE_HEIGHT: case GL_PACK_SKIP_IMAGES: case GL_UNPACK_SKIP_IMAGES: break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glPixelStoref(GLenum pname, GLfloat v) { glPixelStorei(pname, (GLint)v); }

/* ==== texture objects ==================================================== */
int pgl_tex_target(GLenum target, int *face)
{
    if (face) *face = 0;
    switch (target) {
    case GL_TEXTURE_1D: return PGL_TEX_1D;
    case GL_TEXTURE_2D: return PGL_TEX_2D;
    case GL_TEXTURE_3D: return PGL_TEX_3D;
    case GL_TEXTURE_CUBE_MAP: return PGL_TEX_CUBE;
    case GL_TEXTURE_RECTANGLE: return PGL_TEX_RECT;
    case GL_TEXTURE_2D_ARRAY: return PGL_TEX_2D_ARRAY;
    }
    if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) { if (face) *face = (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X); return PGL_TEX_CUBE; }
    return -1;
}

static gl_texture *tex_new(GLuint name, int tgt)
{
    gl_texture *t = pgl_zalloc(sizeof *t);
    t->name = name; t->tgt = tgt;
    t->samp.min_filter = tgt == PGL_TEX_RECT ? GL_LINEAR : GL_NEAREST_MIPMAP_LINEAR; t->samp.mag_filter = GL_LINEAR;
    t->samp.wrap_s = t->samp.wrap_t = t->samp.wrap_r = tgt == PGL_TEX_RECT ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    t->samp.min_lod = -1000; t->samp.max_lod = 1000; t->samp.max_level = 1000;
    t->samp.compare_func = GL_LEQUAL; t->samp.compare_mode = GL_NONE;
    t->drv = C->drv->texture_create(C->drv, tgt);
    return t;
}
void pgl_tex_free(gl_context *c, gl_texture *t)
{
    pgl_fbo_detach_tex(c, t);
    c->drv->texture_destroy(c->drv, t->drv);
    for (int f = 0; f < 6; f++) for (int l = 0; l < PGL_MAX_LEVELS; l++) if (t->img[f][l].img) c->drv->image_destroy(c->drv, t->img[f][l].img);
    free(t);
}
gl_texture *pgl_tex_lookup(GLuint name) { gl_texture *t = nt_get(&C->sh->textures, name); return nt_live(t) ? t : NULL; }
gl_texture *pgl_tex_bound(int unit, int tgt)
{
    if (unit < 0 || unit >= MAX_IMAGE_UNITS || tgt < 0 || tgt >= PGL_TEX_TARGETS) return NULL;
    GLuint name = C->a.bound_tex[unit][tgt];
    if (name) { gl_texture *t = pgl_tex_lookup(name); if (t) return t; }
    if (!C->default_tex[tgt]) C->default_tex[tgt] = tex_new(0, tgt);
    return C->default_tex[tgt];
}
static gl_texture *cur_tex(GLenum target, int *face)
{
    int tgt = pgl_tex_target(target, face);
    if (tgt < 0) { pgl_error(GL_INVALID_ENUM); return NULL; }
    return pgl_tex_bound(C->a.active_unit, tgt);
}

PGLAPI void glGenTextures(GLsizei n, GLuint *ids) { CTX_OR_RETURN(); if (n <= 0) return; GLuint s = nt_alloc(&C->sh->textures, n); for (int i = 0; i < n; i++) ids[i] = s + (GLuint)i; }
PGLAPI void glBindTexture(GLenum target, GLuint name)
{
    CTX_OR_RETURN(); DL(DL_BINDTEXTURE, 2, DI(target), DI(name));
    int tgt = pgl_tex_target(target, NULL);
    if (tgt < 0) { pgl_error(GL_INVALID_ENUM); return; }
    if (name) {
        gl_texture *t = nt_get(&C->sh->textures, name);
        if (!nt_live(t)) { t = tex_new(name, tgt); nt_set(&C->sh->textures, name, t); }
        else if (t->tgt != tgt) { pgl_error(GL_INVALID_OPERATION); return; }
    }
    C->a.bound_tex[C->a.active_unit][tgt] = name;
}
PGLAPI void glDeleteTextures(GLsizei n, const GLuint *ids)
{
    CTX_OR_RETURN();
    for (int i = 0; i < n; i++) {
        gl_texture *t = nt_get(&C->sh->textures, ids[i]);
        if (!ids[i] || !t) continue;
        nt_set(&C->sh->textures, ids[i], NULL);
        if (t == NT_RESERVED) continue;
        for (int u = 0; u < MAX_IMAGE_UNITS; u++) for (int k = 0; k < PGL_TEX_TARGETS; k++) if (C->a.bound_tex[u][k] == ids[i]) C->a.bound_tex[u][k] = 0;
        pgl_tex_free(C, t);
    }
}
PGLAPI GLboolean glIsTexture(GLuint name) { CTX_OR_RETURN(0); return name && pgl_tex_lookup(name) != NULL; }
PGLAPI void glActiveTexture(GLenum t)
{
    CTX_OR_RETURN(); DL(DL_ACTIVETEXTURE, 1, DI(t));
    if (t - GL_TEXTURE0 >= MAX_IMAGE_UNITS) { pgl_error(GL_INVALID_ENUM); return; }
    C->a.active_unit = (int)(t - GL_TEXTURE0);
    if (C->a.matrix_mode == GL_TEXTURE) C->cur_stack = &C->texmat[C->a.active_unit < MAX_TEX_UNITS ? C->a.active_unit : 0];
}
PGLAPI GLboolean glAreTexturesResident(GLsizei n, const GLuint *t, GLboolean *r) { (void)t; for (int i = 0; i < n; i++) r[i] = 1; return 1; }
PGLAPI void glPrioritizeTextures(GLsizei n, const GLuint *t, const GLclampf *p) { (void)n; (void)t; (void)p; }

void pgl_tex_storage(gl_texture *t, int face, int level, int w, int h, GLenum internal)
{
    gl_image *im = &t->img[face][level];
    GLenum base = pgl_base_format(internal);
    int fmt = (base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL) ? PGL_FMT_D24S8 : PGL_FMT_BGRA8;
    GLenum oldbase = im->img ? pgl_base_format(im->internal) : 0;
    int oldfmt = (oldbase == GL_DEPTH_COMPONENT || oldbase == GL_DEPTH_STENCIL) ? PGL_FMT_D24S8 : PGL_FMT_BGRA8;
    if (!im->img || im->w != w || im->h != h || oldfmt != fmt) {
        drv_image *ni = (w > 0 && h > 0) ? C->drv->image_create(C->drv, w, h, fmt) : NULL;
        C->drv->texture_set_image(C->drv, t->drv, face, level, ni);
        if (im->img) C->drv->image_destroy(C->drv, im->img);
        im->img = ni;
    }
    im->w = w; im->h = h; im->internal = internal;
    if (level == 0 || !t->base_format) t->base_format = base;
}

drv_image *pgl_tex_complete(gl_texture *t)
{
    int base = t->samp.base_level;
    if (base < 0 || base >= PGL_MAX_LEVELS) return NULL;
    gl_image *b = &t->img[0][base];
    if (!b->img || b->w <= 0 || b->h <= 0) return NULL;
    int faces = t->tgt == PGL_TEX_CUBE ? 6 : 1;
    for (int f = 1; f < faces; f++) if (!t->img[f][base].img || t->img[f][base].w != b->w || t->img[f][base].h != b->h) return NULL;
    int mip = t->samp.min_filter != GL_NEAREST && t->samp.min_filter != GL_LINEAR;
    if (mip) {
        int w = b->w, h = b->h;
        for (int l = base + 1; l < PGL_MAX_LEVELS && l <= t->samp.max_level && (w > 1 || h > 1); l++) {
            w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
            for (int f = 0; f < faces; f++) if (!t->img[f][l].img || t->img[f][l].w != w || t->img[f][l].h != h) return NULL;
        }
    }
    return b->img;
}

static void gen_mipmaps(gl_texture *t)
{
    int base = t->samp.base_level;
    if (base < 0 || base >= PGL_MAX_LEVELS) return;
    int faces = t->tgt == PGL_TEX_CUBE ? 6 : 1;
    for (int f = 0; f < faces; f++) {
        gl_image *b = &t->img[f][base];
        if (!b->img) continue;
        int w = b->w, h = b->h;
        u32 *src = malloc((size_t)w * h * 4);
        C->drv->image_read(C->drv, b->img, 0, 0, w, h, src, w);
        int depth = pgl_base_format(b->internal) == GL_DEPTH_COMPONENT || pgl_base_format(b->internal) == GL_DEPTH_STENCIL;
        for (int l = base + 1; l < PGL_MAX_LEVELS && l <= t->samp.max_level && (w > 1 || h > 1); l++) {
            int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
            u32 *dst = malloc((size_t)nw * nh * 4);
            for (int y = 0; y < nh; y++) {
                int y0 = h > 1 ? y * 2 : 0, y1 = h > 1 ? y * 2 + 1 : 0;
                for (int x = 0; x < nw; x++) {
                    int x0 = w > 1 ? x * 2 : 0, x1 = w > 1 ? x * 2 + 1 : 0;
                    u32 a = src[(size_t)y0 * w + x0], bq = src[(size_t)y0 * w + x1], c = src[(size_t)y1 * w + x0], d = src[(size_t)y1 * w + x1];
                    if (depth) { dst[(size_t)y * nw + x] = a; continue; }
                    u32 o = 0;
                    for (int sh = 0; sh < 32; sh += 8) o |= ((((a >> sh) & 255) + ((bq >> sh) & 255) + ((c >> sh) & 255) + ((d >> sh) & 255) + 2) >> 2) << sh;
                    dst[(size_t)y * nw + x] = o;
                }
            }
            pgl_tex_storage(t, f, l, nw, nh, b->internal);
            if (t->img[f][l].img) C->drv->image_write(C->drv, t->img[f][l].img, 0, 0, nw, nh, dst, nw);
            free(src);
            src = dst; w = nw; h = nh;
        }
        free(src);
    }
}
PGLAPI void glGenerateMipmap(GLenum target) { CTX_OR_RETURN(); gl_texture *t = cur_tex(target, NULL); if (t) gen_mipmaps(t); }

static const void *unpack_ptr(const void *p)
{
    if (C->pixel_unpack_buf) return C->pixel_unpack_buf->data ? C->pixel_unpack_buf->data + (size_t)p : NULL;
    return p;
}

static void tex_image(GLenum target, GLint level, GLint internal, int w, int h, GLenum format, GLenum type, const void *pixels)
{
    if (target == GL_PROXY_TEXTURE_2D || target == GL_PROXY_TEXTURE_1D || target == GL_PROXY_TEXTURE_CUBE_MAP) return;
    int face;
    gl_texture *t = cur_tex(target, &face);
    if (!t) return;
    if (t->tgt == PGL_TEX_3D || t->tgt == PGL_TEX_2D_ARRAY) { pgl_error(GL_INVALID_OPERATION); return; }
    if (level < 0 || level >= PGL_MAX_LEVELS || w < 0 || h < 0 || w > PGL_MAX_TEX_SIZE || h > PGL_MAX_TEX_SIZE) { pgl_error(GL_INVALID_VALUE); return; }
    GLenum base = pgl_base_format((GLenum)internal);
    if (!base) { pgl_error(GL_INVALID_VALUE); return; }
    int depth = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
    if (depth != (format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL)) { pgl_error(GL_INVALID_OPERATION); return; }
    pgl_tex_storage(t, face, level, w, h, (GLenum)internal);
    pixels = unpack_ptr(pixels);
    gl_image *im = &t->img[face][level];
    if (pixels && im->img && w > 0 && h > 0) {
        u32 *tmp = malloc((size_t)w * h * 4);
        if (!pgl_unpack_pixels(&C->unpack, w, h, format, type, pixels, base, depth, tmp)) pgl_error(GL_INVALID_ENUM);
        else C->drv->image_write(C->drv, im->img, 0, 0, w, h, tmp, w);
        free(tmp);
    }
    if (level == t->samp.base_level && t->gen_mipmap && pixels) gen_mipmaps(t);
}
PGLAPI void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void *pixels)
{ CTX_OR_RETURN(); (void)border; tex_image(target, level, internal, w, h, format, type, pixels); }
PGLAPI void glTexImage1D(GLenum target, GLint level, GLint internal, GLsizei w, GLint border, GLenum format, GLenum type, const void *pixels)
{ CTX_OR_RETURN(); (void)border; tex_image(target, level, internal, w, 1, format, type, pixels); }
PGLAPI void glTexImage3D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLsizei d, GLint border, GLenum format, GLenum type, const void *pixels)
{ CTX_OR_RETURN(); (void)target; (void)level; (void)internal; (void)w; (void)h; (void)d; (void)border; (void)format; (void)type; (void)pixels; pgl_error(GL_INVALID_OPERATION); }
PGLAPI void glTexStorage2D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h)
{
    CTX_OR_RETURN();
    gl_texture *t = cur_tex(target, NULL);
    if (!t) return;
    int faces = t->tgt == PGL_TEX_CUBE ? 6 : 1;
    for (int l = 0; l < levels && l < PGL_MAX_LEVELS; l++) {
        for (int f = 0; f < faces; f++) pgl_tex_storage(t, f, l, w, h, internal);
        w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
    }
}

static void tex_sub_image(GLenum target, GLint level, int x, int y, int w, int h, GLenum format, GLenum type, const void *pixels)
{
    int face;
    gl_texture *t = cur_tex(target, &face);
    if (!t) return;
    if (level < 0 || level >= PGL_MAX_LEVELS) { pgl_error(GL_INVALID_VALUE); return; }
    gl_image *im = &t->img[face][level];
    if (!im->img) { pgl_error(GL_INVALID_OPERATION); return; }
    if (x < 0 || y < 0 || w < 0 || h < 0 || x + w > im->w || y + h > im->h) { pgl_error(GL_INVALID_VALUE); return; }
    pixels = unpack_ptr(pixels);
    if (!pixels || !w || !h) return;
    GLenum base = pgl_base_format(im->internal);
    int depth = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
    u32 *tmp = malloc((size_t)w * h * 4);
    if (!pgl_unpack_pixels(&C->unpack, w, h, format, type, pixels, base, depth, tmp)) pgl_error(GL_INVALID_ENUM);
    else C->drv->image_write(C->drv, im->img, x, y, w, h, tmp, w);
    free(tmp);
    if (level == t->samp.base_level && t->gen_mipmap) gen_mipmaps(t);
}
PGLAPI void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels)
{ CTX_OR_RETURN(); tex_sub_image(target, level, x, y, w, h, format, type, pixels); }
PGLAPI void glTexSubImage1D(GLenum target, GLint level, GLint x, GLsizei w, GLenum format, GLenum type, const void *pixels)
{ CTX_OR_RETURN(); tex_sub_image(target, level, x, 0, w, 1, format, type, pixels); }
PGLAPI void glCompressedTexImage2D(GLenum target, GLint level, GLenum internal, GLsizei w, GLsizei h, GLint border, GLsizei size, const void *data)
{ CTX_OR_RETURN(); (void)target; (void)level; (void)internal; (void)w; (void)h; (void)border; (void)size; (void)data; pgl_error(GL_INVALID_ENUM); }

/* the image glReadPixels / glCopyTex* read from */
static drv_image *read_source(int depth, int *w, int *h)
{
    if (C->read_fbo) {
        gl_framebuffer *fb = C->read_fbo;
        const gl_attach *a = depth ? &fb->depth : (fb->readbuf >= GL_COLOR_ATTACHMENT0 && fb->readbuf < GL_COLOR_ATTACHMENT0 + PGL_MAX_DRAWBUFS ? &fb->color[fb->readbuf - GL_COLOR_ATTACHMENT0] : NULL);
        if (!a) return NULL;
        extern void pgl_attach_size(const gl_attach *a, int *w, int *h);
        pgl_attach_size(a, w, h);
        return pgl_attach_image(a);
    }
    *w = C->win_w; *h = C->win_h;
    return depth ? C->win_depth : C->win_color;
}

static void copy_tex(GLenum target, GLint level, int dx, int dy, int x, int y, int w, int h, GLenum internal, int define)
{
    int face, sw, sh;
    gl_texture *t = cur_tex(target, &face);
    if (!t || level < 0 || level >= PGL_MAX_LEVELS) return;
    if (define) pgl_tex_storage(t, face, level, w, h, internal);
    gl_image *im = &t->img[face][level];
    if (!im->img) { pgl_error(GL_INVALID_OPERATION); return; }
    GLenum base = pgl_base_format(im->internal);
    int depth = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
    drv_image *src = read_source(depth, &sw, &sh);
    if (!src || w <= 0 || h <= 0) return;
    u32 *tmp = malloc((size_t)w * h * 4);
    C->drv->image_read(C->drv, src, x, y, w, h, tmp, w);
    if (!depth) for (size_t i = 0; i < (size_t)w * h; i++) { u32 v = tmp[i]; tmp[i] = base_map(base, (v >> 16) & 255, (v >> 8) & 255, v & 255, v >> 24); }
    C->drv->image_write(C->drv, im->img, dx, dy, w, h, tmp, w);
    free(tmp);
    if (level == t->samp.base_level && t->gen_mipmap) gen_mipmaps(t);
}
PGLAPI void glCopyTexImage2D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w, GLsizei h, GLint border)
{ CTX_OR_RETURN(); (void)border; copy_tex(target, level, 0, 0, x, y, w, h, internal, 1); }
PGLAPI void glCopyTexSubImage2D(GLenum target, GLint level, GLint dx, GLint dy, GLint x, GLint y, GLsizei w, GLsizei h)
{ CTX_OR_RETURN(); copy_tex(target, level, dx, dy, x, y, w, h, 0, 0); }
PGLAPI void glCopyTexImage1D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w, GLint border)
{ CTX_OR_RETURN(); (void)border; copy_tex(target, level, 0, 0, x, y, w, 1, internal, 1); }
PGLAPI void glCopyTexSubImage1D(GLenum target, GLint level, GLint dx, GLint x, GLint y, GLsizei w)
{ CTX_OR_RETURN(); copy_tex(target, level, dx, 0, x, y, w, 1, 0, 0); }

static void tex_param(GLenum target, GLenum pname, const float *v, int is_int)
{
    gl_texture *t = cur_tex(target, NULL);
    if (!t) return;
    GLenum e = (GLenum)(int)v[0];
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: t->samp.min_filter = (u16)e; break;
    case GL_TEXTURE_MAG_FILTER: t->samp.mag_filter = (u16)e; break;
    case GL_TEXTURE_WRAP_S: t->samp.wrap_s = (u16)e; break;
    case GL_TEXTURE_WRAP_T: t->samp.wrap_t = (u16)e; break;
    case GL_TEXTURE_WRAP_R: t->samp.wrap_r = (u16)e; break;
    case GL_TEXTURE_BASE_LEVEL: t->samp.base_level = (int)v[0]; break;
    case GL_TEXTURE_MAX_LEVEL: t->samp.max_level = (int)v[0]; break;
    case GL_TEXTURE_MIN_LOD: t->samp.min_lod = v[0]; break;
    case GL_TEXTURE_MAX_LOD: t->samp.max_lod = v[0]; break;
    case GL_TEXTURE_LOD_BIAS: t->samp.lod_bias = v[0]; break;
    case GL_TEXTURE_COMPARE_MODE: t->samp.compare_mode = (u16)e; break;
    case GL_TEXTURE_COMPARE_FUNC: t->samp.compare_func = (u16)e; break;
    case GL_GENERATE_MIPMAP: t->gen_mipmap = v[0] != 0; break;
    case GL_TEXTURE_BORDER_COLOR: for (int i = 0; i < 4; i++) t->samp.border[i] = is_int ? v[i] / 2147483647.0f : v[i]; break;
    case GL_TEXTURE_PRIORITY: case GL_TEXTURE_MAX_ANISOTROPY_EXT: case GL_DEPTH_TEXTURE_MODE: case GL_TEXTURE_SWIZZLE_R: case GL_TEXTURE_SWIZZLE_G:
    case GL_TEXTURE_SWIZZLE_B: case GL_TEXTURE_SWIZZLE_A: break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glTexParameteri(GLenum target, GLenum pname, GLint v) { CTX_OR_RETURN(); DL(DL_TEXPARAM, 3, DI(target), DI(pname), DF(v)); float f[4] = { (float)v, 0, 0, 0 }; tex_param(target, pname, f, 1); }
PGLAPI void glTexParameterf(GLenum target, GLenum pname, GLfloat v) { CTX_OR_RETURN(); DL(DL_TEXPARAM, 3, DI(target), DI(pname), DF(v)); float f[4] = { v, 0, 0, 0 }; tex_param(target, pname, f, 0); }
PGLAPI void glTexParameteriv(GLenum target, GLenum pname, const GLint *v)
{
    CTX_OR_RETURN();
    float f[4] = { (float)v[0], 0, 0, 0 };
    if (pname == GL_TEXTURE_BORDER_COLOR) for (int i = 1; i < 4; i++) f[i] = (float)v[i];
    tex_param(target, pname, f, 1);
}
PGLAPI void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *v)
{
    CTX_OR_RETURN();
    float f[4] = { v[0], 0, 0, 0 };
    if (pname == GL_TEXTURE_BORDER_COLOR) for (int i = 1; i < 4; i++) f[i] = v[i];
    tex_param(target, pname, f, 0);
}
PGLAPI void glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *v)
{
    CTX_OR_RETURN();
    gl_texture *t = cur_tex(target, NULL);
    if (!t) return;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: *v = t->samp.min_filter; break;
    case GL_TEXTURE_MAG_FILTER: *v = t->samp.mag_filter; break;
    case GL_TEXTURE_WRAP_S: *v = t->samp.wrap_s; break;
    case GL_TEXTURE_WRAP_T: *v = t->samp.wrap_t; break;
    case GL_TEXTURE_WRAP_R: *v = t->samp.wrap_r; break;
    case GL_TEXTURE_BASE_LEVEL: *v = (float)t->samp.base_level; break;
    case GL_TEXTURE_MAX_LEVEL: *v = (float)t->samp.max_level; break;
    case GL_TEXTURE_MIN_LOD: *v = t->samp.min_lod; break;
    case GL_TEXTURE_MAX_LOD: *v = t->samp.max_lod; break;
    case GL_TEXTURE_LOD_BIAS: *v = t->samp.lod_bias; break;
    case GL_TEXTURE_COMPARE_MODE: *v = t->samp.compare_mode; break;
    case GL_TEXTURE_COMPARE_FUNC: *v = t->samp.compare_func; break;
    case GL_GENERATE_MIPMAP: *v = (float)t->gen_mipmap; break;
    case GL_TEXTURE_BORDER_COLOR: memcpy(v, t->samp.border, 16); break;
    case GL_TEXTURE_RESIDENT: *v = 1; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetTexParameteriv(GLenum target, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    float f[4] = { 0, 0, 0, 0 };
    glGetTexParameterfv(target, pname, f);
    int n = pname == GL_TEXTURE_BORDER_COLOR ? 4 : 1;
    for (int i = 0; i < n; i++) v[i] = (GLint)f[i];
}
PGLAPI void glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint *v)
{
    CTX_OR_RETURN();
    int face;
    *v = 0;
    if (target == GL_PROXY_TEXTURE_2D) { if (pname == GL_TEXTURE_WIDTH || pname == GL_TEXTURE_HEIGHT) *v = PGL_MAX_TEX_SIZE; return; }
    gl_texture *t = cur_tex(target, &face);
    if (!t || level < 0 || level >= PGL_MAX_LEVELS) return;
    gl_image *im = &t->img[face][level];
    GLenum base = pgl_base_format(im->internal);
    int color = im->img && base != GL_DEPTH_COMPONENT && base != GL_DEPTH_STENCIL;
    switch (pname) {
    case GL_TEXTURE_WIDTH: *v = im->img ? im->w : 0; break;
    case GL_TEXTURE_HEIGHT: *v = im->img ? im->h : 0; break;
    case GL_TEXTURE_DEPTH: *v = im->img ? 1 : 0; break;
    case GL_TEXTURE_INTERNAL_FORMAT: *v = im->img ? (GLint)im->internal : 1; break;
    case GL_TEXTURE_BORDER: *v = 0; break;
    case GL_TEXTURE_RED_SIZE: *v = color && base != GL_ALPHA ? 8 : 0; break;
    case GL_TEXTURE_GREEN_SIZE: case GL_TEXTURE_BLUE_SIZE: *v = color && (base == GL_RGB || base == GL_RGBA) ? 8 : 0; break;
    case GL_TEXTURE_ALPHA_SIZE: *v = color && (base == GL_RGBA || base == GL_ALPHA || base == GL_LUMINANCE_ALPHA) ? 8 : 0; break;
    case GL_TEXTURE_LUMINANCE_SIZE: *v = color && (base == GL_LUMINANCE || base == GL_LUMINANCE_ALPHA) ? 8 : 0; break;
    case GL_TEXTURE_INTENSITY_SIZE: *v = color && base == GL_INTENSITY ? 8 : 0; break;
    case GL_TEXTURE_DEPTH_SIZE: *v = im->img && !color ? 24 : 0; break;
    case GL_TEXTURE_COMPRESSED: *v = 0; break;
    default: pgl_error(GL_INVALID_ENUM);
    }
}
PGLAPI void glGetTexLevelParameterfv(GLenum target, GLint level, GLenum pname, GLfloat *v) { GLint i = 0; glGetTexLevelParameteriv(target, level, pname, &i); *v = (float)i; }

static void *pack_ptr(void *p)
{
    if (C->pixel_pack_buf) return C->pixel_pack_buf->data ? C->pixel_pack_buf->data + (size_t)p : NULL;
    return p;
}
PGLAPI void glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void *pixels)
{
    CTX_OR_RETURN();
    int face;
    gl_texture *t = cur_tex(target, &face);
    pixels = pack_ptr(pixels);
    if (!t || level < 0 || level >= PGL_MAX_LEVELS || !pixels) return;
    gl_image *im = &t->img[face][level];
    if (!im->img) { pgl_error(GL_INVALID_OPERATION); return; }
    GLenum base = pgl_base_format(im->internal);
    int depth = base == GL_DEPTH_COMPONENT || base == GL_DEPTH_STENCIL;
    u32 *tmp = malloc((size_t)im->w * im->h * 4);
    C->drv->image_read(C->drv, im->img, 0, 0, im->w, im->h, tmp, im->w);
    if (!pgl_pack_pixels(&C->pack, im->w, im->h, format, type, tmp, depth, pixels)) pgl_error(GL_INVALID_ENUM);
    free(tmp);
}

/* ==== pixel rectangles =================================================== */
PGLAPI void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels)
{
    CTX_OR_RETURN();
    pixels = pack_ptr(pixels);
    if (w < 0 || h < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (!pixels || !w || !h) return;
    int depth = format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX || format == GL_DEPTH_STENCIL, sw, sh;
    drv_image *src = read_source(depth, &sw, &sh);
    if (!src) { pgl_error(GL_INVALID_OPERATION); return; }
    u32 *tmp = malloc((size_t)w * h * 4);
    C->drv->image_read(C->drv, src, x, y, w, h, tmp, w);
    if (!pgl_pack_pixels(&C->pack, w, h, format, type, tmp, depth, pixels)) pgl_error(GL_INVALID_ENUM);
    free(tmp);
}

static void raster_pos(float x, float y, float z, float w)
{
    float mvp[16], v[4] = { x, y, z, w }, c[4];
    mat_mul(mvp, MTOP(&C->projection), MTOP(&C->modelview));
    for (int i = 0; i < 4; i++) c[i] = mvp[i] * v[0] + mvp[4 + i] * v[1] + mvp[8 + i] * v[2] + mvp[12 + i] * v[3];
    if (c[3] == 0 || c[0] < -c[3] || c[0] > c[3] || c[1] < -c[3] || c[1] > c[3] || c[2] < -c[3] || c[2] > c[3]) { C->a.raster_valid = 0; return; }
    C->a.raster_valid = 1;
    C->a.raster_pos[0] = (c[0] / c[3] * 0.5f + 0.5f) * (float)C->a.viewport[2] + (float)C->a.viewport[0];
    C->a.raster_pos[1] = (c[1] / c[3] * 0.5f + 0.5f) * (float)C->a.viewport[3] + (float)C->a.viewport[1];
    C->a.raster_pos[2] = (c[2] / c[3] * 0.5f + 0.5f) * (C->a.depth_far - C->a.depth_near) + C->a.depth_near;
    C->a.raster_pos[3] = c[3];
}
PGLAPI void glRasterPos2f(GLfloat x, GLfloat y) { CTX_OR_RETURN(); raster_pos(x, y, 0, 1); }
PGLAPI void glRasterPos3f(GLfloat x, GLfloat y, GLfloat z) { CTX_OR_RETURN(); raster_pos(x, y, z, 1); }
PGLAPI void glRasterPos4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w) { CTX_OR_RETURN(); raster_pos(x, y, z, w); }
PGLAPI void glRasterPos2i(GLint x, GLint y) { CTX_OR_RETURN(); raster_pos((float)x, (float)y, 0, 1); }
PGLAPI void glRasterPos3i(GLint x, GLint y, GLint z) { CTX_OR_RETURN(); raster_pos((float)x, (float)y, (float)z, 1); }
PGLAPI void glRasterPos2d(GLdouble x, GLdouble y) { CTX_OR_RETURN(); raster_pos((float)x, (float)y, 0, 1); }
PGLAPI void glRasterPos3d(GLdouble x, GLdouble y, GLdouble z) { CTX_OR_RETURN(); raster_pos((float)x, (float)y, (float)z, 1); }
PGLAPI void glRasterPos2s(GLshort x, GLshort y) { CTX_OR_RETURN(); raster_pos(x, y, 0, 1); }
PGLAPI void glRasterPos2fv(const GLfloat *v) { CTX_OR_RETURN(); raster_pos(v[0], v[1], 0, 1); }
PGLAPI void glRasterPos3fv(const GLfloat *v) { CTX_OR_RETURN(); raster_pos(v[0], v[1], v[2], 1); }
PGLAPI void glRasterPos2iv(const GLint *v) { CTX_OR_RETURN(); raster_pos((float)v[0], (float)v[1], 0, 1); }
static void window_pos(float x, float y, float z) { C->a.raster_valid = 1; C->a.raster_pos[0] = x; C->a.raster_pos[1] = y; C->a.raster_pos[2] = z; C->a.raster_pos[3] = 1; }
PGLAPI void glWindowPos2i(GLint x, GLint y) { CTX_OR_RETURN(); window_pos((float)x, (float)y, 0); }
PGLAPI void glWindowPos2f(GLfloat x, GLfloat y) { CTX_OR_RETURN(); window_pos(x, y, 0); }
PGLAPI void glWindowPos3f(GLfloat x, GLfloat y, GLfloat z) { CTX_OR_RETURN(); window_pos(x, y, z); }
PGLAPI void glWindowPos2d(GLdouble x, GLdouble y) { CTX_OR_RETURN(); window_pos((float)x, (float)y, 0); }
PGLAPI void glWindowPos3i(GLint x, GLint y, GLint z) { CTX_OR_RETURN(); window_pos((float)x, (float)y, (float)z); }
PGLAPI void glBitmap(GLsizei w, GLsizei h, GLfloat xo, GLfloat yo, GLfloat xm, GLfloat ym, const GLubyte *bits)
{
    CTX_OR_RETURN(); (void)w; (void)h; (void)xo; (void)yo; (void)bits;
    if (C->a.raster_valid) { C->a.raster_pos[0] += xm; C->a.raster_pos[1] += ym; }
}
PGLAPI void glDrawPixels(GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels)
{
    CTX_OR_RETURN();
    pixels = unpack_ptr(pixels);
    if (w < 0 || h < 0) { pgl_error(GL_INVALID_VALUE); return; }
    if (!pixels || !w || !h || !C->a.raster_valid || C->render_mode != GL_RENDER) return;
    if (format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX || format == GL_DEPTH_STENCIL) return;
    pgl_draw_state ds;
    if (!pgl_build_state(C, &ds, NULL) || !ds.color[0]) return;
    u32 *tmp = malloc((size_t)w * h * 4);
    if (!pgl_unpack_pixels(&C->unpack, w, h, format, type, pixels, GL_RGBA, 0, tmp)) { pgl_error(GL_INVALID_ENUM); free(tmp); return; }
    int x0 = (int)pgl_floor(C->a.raster_pos[0] + 0.5f), y0 = (int)pgl_floor(C->a.raster_pos[1] + 0.5f);
    float zx = C->a.pixel_zoom[0], zy = C->a.pixel_zoom[1];
    if (zx == 1.0f && zy == 1.0f && !C->a.blend && !C->a.alpha_test && !C->a.scissor_test) C->drv->image_write(C->drv, ds.color[0], x0, y0, w, h, tmp, w);
    else {
        /* zoom, alpha test, blend, scissor: one destination pixel at a time through a read-modify-write of the covered rectangle */
        int dw = (int)pgl_ceil(pgl_fabs(zx) * (float)w), dh = (int)pgl_ceil(pgl_fabs(zy) * (float)h);
        int dx0 = zx < 0 ? x0 - dw : x0, dy0 = zy < 0 ? y0 - dh : y0;
        if (dw > 0 && dh > 0 && dw < 16384 && dh < 16384) {
            u32 *dst = malloc((size_t)dw * dh * 4);
            C->drv->image_read(C->drv, ds.color[0], dx0, dy0, dw, dh, dst, dw);
            for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) {
                int sx = (int)(((float)x + 0.5f) / pgl_fabs(zx)), sy = (int)(((float)y + 0.5f) / pgl_fabs(zy));
                if (zx < 0) sx = w - 1 - sx;
                if (zy < 0) sy = h - 1 - sy;
                if (sx < 0 || sy < 0 || sx >= w || sy >= h) continue;
                int wx = dx0 + x, wy = dy0 + y;
                if (C->a.scissor_test && (wx < C->a.scissor[0] || wy < C->a.scissor[1] || wx >= C->a.scissor[0] + C->a.scissor[2] || wy >= C->a.scissor[1] + C->a.scissor[3])) continue;
                u32 s = tmp[(size_t)sy * w + sx], *d = &dst[(size_t)y * dw + x];
                u32 sa = s >> 24;
                if (C->a.alpha_test) {
                    u32 ref = pgl_unorm8(C->a.alpha_ref);
                    int pass = C->a.alpha_func == GL_GREATER ? sa > ref : C->a.alpha_func == GL_GEQUAL ? sa >= ref : C->a.alpha_func == GL_LESS ? sa < ref :
                               C->a.alpha_func == GL_LEQUAL ? sa <= ref : C->a.alpha_func == GL_EQUAL ? sa == ref : C->a.alpha_func == GL_NOTEQUAL ? sa != ref : C->a.alpha_func == GL_ALWAYS;
                    if (!pass) continue;
                }
                if (C->a.blend && C->a.blend_src_rgb == GL_SRC_ALPHA && C->a.blend_dst_rgb == GL_ONE_MINUS_SRC_ALPHA) {
                    u32 o = 0;
                    for (int shf = 0; shf < 32; shf += 8) o |= ((((s >> shf) & 255) * sa + ((*d >> shf) & 255) * (255 - sa) + 127) / 255) << shf;
                    *d = o;
                } else *d = s;
            }
            C->drv->image_write(C->drv, ds.color[0], dx0, dy0, dw, dh, dst, dw);
            free(dst);
        }
    }
    free(tmp);
}
PGLAPI void glCopyPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum type)
{
    CTX_OR_RETURN();
    if (type != GL_COLOR || w <= 0 || h <= 0 || !C->a.raster_valid) return;
    int sw, sh;
    drv_image *src = read_source(0, &sw, &sh);
    pgl_draw_state ds;
    if (!src || !pgl_build_state(C, &ds, NULL) || !ds.color[0]) return;
    u32 *tmp = malloc((size_t)w * h * 4);
    C->drv->image_read(C->drv, src, x, y, w, h, tmp, w);
    C->drv->image_write(C->drv, ds.color[0], (int)C->a.raster_pos[0], (int)C->a.raster_pos[1], w, h, tmp, w);
    free(tmp);
}
