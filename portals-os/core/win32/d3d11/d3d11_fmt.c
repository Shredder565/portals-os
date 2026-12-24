/*
 * d3d11_fmt.c - DXGI formats: which ones d3d11.dll takes and their conversion
 * to and from the driver's two image formats (BGRA8 0xAARRGGBB, D24S8).
 * _TYPELESS, _UNORM and _UNORM_SRGB of a format are the same thing here
 * (no sRGB conversion: the rasteriser works on the stored values).
 */
#include "d3d11_priv.h"
#include "dxt.h"

static const struct { DXGI_FORMAT f; d3d11_fmt i; } table[] = {
    { DXGI_FORMAT_B8G8R8A8_UNORM, { FK_BGRA, 4, 0, 0, 0 } }, { DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, { FK_BGRA, 4, 0, 0, 0 } }, { DXGI_FORMAT_B8G8R8A8_TYPELESS, { FK_BGRA, 4, 0, 0, 0 } },
    { DXGI_FORMAT_B8G8R8X8_UNORM, { FK_BGRX, 4, 0, 0, 0 } }, { DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, { FK_BGRX, 4, 0, 0, 0 } }, { DXGI_FORMAT_B8G8R8X8_TYPELESS, { FK_BGRX, 4, 0, 0, 0 } },
    { DXGI_FORMAT_R8G8B8A8_UNORM, { FK_RGBA, 4, 0, 0, 0 } }, { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, { FK_RGBA, 4, 0, 0, 0 } }, { DXGI_FORMAT_R8G8B8A8_TYPELESS, { FK_RGBA, 4, 0, 0, 0 } },
    { DXGI_FORMAT_R8_UNORM, { FK_R8, 1, 0, 0, 0 } }, { DXGI_FORMAT_A8_UNORM, { FK_A8, 1, 0, 0, 0 } }, { DXGI_FORMAT_R8G8_UNORM, { FK_RG8, 2, 0, 0, 0 } },
    { DXGI_FORMAT_BC1_UNORM, { FK_BC1, 8, 0, 1, 0 } }, { DXGI_FORMAT_BC1_UNORM_SRGB, { FK_BC1, 8, 0, 1, 0 } }, { DXGI_FORMAT_BC1_TYPELESS, { FK_BC1, 8, 0, 1, 0 } },
    { DXGI_FORMAT_BC2_UNORM, { FK_BC2, 16, 0, 1, 0 } }, { DXGI_FORMAT_BC2_UNORM_SRGB, { FK_BC2, 16, 0, 1, 0 } }, { DXGI_FORMAT_BC2_TYPELESS, { FK_BC2, 16, 0, 1, 0 } },
    { DXGI_FORMAT_BC3_UNORM, { FK_BC3, 16, 0, 1, 0 } }, { DXGI_FORMAT_BC3_UNORM_SRGB, { FK_BC3, 16, 0, 1, 0 } }, { DXGI_FORMAT_BC3_TYPELESS, { FK_BC3, 16, 0, 1, 0 } },
    { DXGI_FORMAT_B5G6R5_UNORM, { FK_B5G6R5, 2, 0, 0, 1 } }, { DXGI_FORMAT_B5G5R5A1_UNORM, { FK_B5G5R5A1, 2, 0, 0, 1 } },
    /* more than 8 bits per channel: kept as 8-bit unorm (values outside [0, 1] are clamped) */
    { DXGI_FORMAT_R32G32B32A32_FLOAT, { FK_RGBA32F, 16, 0, 0, 1 } }, { DXGI_FORMAT_R16G16B16A16_FLOAT, { FK_RGBA16F, 8, 0, 0, 1 } },
    { DXGI_FORMAT_R32_FLOAT, { FK_R32F, 4, 0, 0, 1 } }, { DXGI_FORMAT_R16_FLOAT, { FK_R16F, 2, 0, 0, 1 } },
    { DXGI_FORMAT_R16G16_FLOAT, { FK_RG16F, 4, 0, 0, 1 } }, { DXGI_FORMAT_R32G32_FLOAT, { FK_RG32F, 8, 0, 0, 1 } },
    { DXGI_FORMAT_R16G16B16A16_UNORM, { FK_RGBA16, 8, 0, 0, 1 } }, { DXGI_FORMAT_R16_UNORM, { FK_R16, 2, 0, 0, 1 } },
    { DXGI_FORMAT_R10G10B10A2_UNORM, { FK_RGB10A2, 4, 0, 0, 1 } },
    /* depth: one D24S8 image whatever the precision */
    { DXGI_FORMAT_D24_UNORM_S8_UINT, { FK_D24S8, 4, 1, 0, 0 } }, { DXGI_FORMAT_R24G8_TYPELESS, { FK_D24S8, 4, 1, 0, 0 } }, { DXGI_FORMAT_R24_UNORM_X8_TYPELESS, { FK_D24S8, 4, 1, 0, 0 } },
    { DXGI_FORMAT_D32_FLOAT, { FK_D32F, 4, 1, 0, 1 } }, { DXGI_FORMAT_R32_TYPELESS, { FK_D32F, 4, 1, 0, 1 } },
    { DXGI_FORMAT_D16_UNORM, { FK_D16, 2, 1, 0, 0 } }, { DXGI_FORMAT_R16_TYPELESS, { FK_D16, 2, 1, 0, 0 } },
};

const d3d11_fmt *d3d11_format(DXGI_FORMAT f)
{
    for (size_t i = 0; i < PGL_COUNT(table); i++) if (table[i].f == f) return &table[i].i;
    return NULL;
}
UINT d3d11_pitch(const d3d11_fmt *fi, UINT w) { return fi->block ? ((w + 3) / 4) * fi->bpp : w * fi->bpp; }
UINT d3d11_rows(const d3d11_fmt *fi, UINT h) { return fi->block ? (h + 3) / 4 : h; }

static inline float half(u16 h)
{
    u32 s = (u32)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, v;
    if (e == 0) { if (!m) v = s; else { e = 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; v = s | ((e + 112) << 23) | (m << 13); } }
    else if (e == 31) v = s | 0x7F800000u | (m << 13);
    else v = s | ((e + 112) << 23) | (m << 13);
    return u2f(v);
}
static inline u16 to_half(float f)
{
    u32 b = f2u(f), s = (b >> 16) & 0x8000u;
    s32 e = (s32)((b >> 23) & 255) - 112;
    u32 m = b & 0x7FFFFFu;
    if (e <= 0) return (u16)s;                                   /* our values are k / 255: never denormal as a half, except 0 */
    if (e >= 31) return (u16)(s | 0x7C00u);
    return (u16)(s | ((u32)e << 10) | ((m + 0x1000u) >> 13));
}
static inline u32 pack(float r, float g, float b, float a) { return (pgl_unorm8(a) << 24) | (pgl_unorm8(r) << 16) | (pgl_unorm8(g) << 8) | pgl_unorm8(b); }

void d3d11_to_image(const d3d11_fmt *fi, const u8 *src, UINT pitch, u32 *dst, UINT w, UINT h)
{
    if (fi->block) {
        int kind = fi->kind == FK_BC1 ? 1 : fi->kind == FK_BC2 ? 3 : 5;
        for (UINT by = 0; by < (h + 3) / 4; by++) for (UINT bx = 0; bx < (w + 3) / 4; bx++) {
            u32 px[16];
            pgl_dxt_block(src + (size_t)by * pitch + (size_t)bx * fi->bpp, kind, px);
            for (UINT y = 0; y < 4 && by * 4 + y < h; y++) for (UINT x = 0; x < 4 && bx * 4 + x < w; x++) dst[(size_t)(by * 4 + y) * w + bx * 4 + x] = px[y * 4 + x];
        }
        return;
    }
    for (UINT y = 0; y < h; y++) {
        const u8 *p = src + (size_t)y * pitch;
        u32 *o = dst + (size_t)y * w;
        switch (fi->kind) {
        case FK_BGRA: memcpy(o, p, (size_t)w * 4); break;
        case FK_BGRX: for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, p + x * 4, 4); o[x] = v | 0xFF000000u; } break;
        case FK_RGBA: for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, p + x * 4, 4); o[x] = (v & 0xFF00FF00u) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF); } break;
        case FK_R8: for (UINT x = 0; x < w; x++) o[x] = 0xFF000000u | ((u32)p[x] << 16); break;
        case FK_A8: for (UINT x = 0; x < w; x++) o[x] = (u32)p[x] << 24; break;
        case FK_RG8: for (UINT x = 0; x < w; x++) o[x] = 0xFF000000u | ((u32)p[x * 2] << 16) | ((u32)p[x * 2 + 1] << 8); break;
        case FK_B5G6R5: for (UINT x = 0; x < w; x++) { u32 v = p[x * 2] | ((u32)p[x * 2 + 1] << 8); o[x] = 0xFF000000u | (pgl_dxt_x5(v >> 11) << 16) | (pgl_dxt_x6((v >> 5) & 63) << 8) | pgl_dxt_x5(v & 31); } break;
        case FK_B5G5R5A1: for (UINT x = 0; x < w; x++) { u32 v = p[x * 2] | ((u32)p[x * 2 + 1] << 8); o[x] = ((v & 0x8000u) ? 0xFF000000u : 0) | (pgl_dxt_x5((v >> 10) & 31) << 16) | (pgl_dxt_x5((v >> 5) & 31) << 8) | pgl_dxt_x5(v & 31); } break;
        case FK_RGBA32F: for (UINT x = 0; x < w; x++) { float f[4]; memcpy(f, p + x * 16, 16); o[x] = pack(f[0], f[1], f[2], f[3]); } break;
        case FK_RGBA16F: for (UINT x = 0; x < w; x++) { u16 v[4]; memcpy(v, p + x * 8, 8); o[x] = pack(half(v[0]), half(v[1]), half(v[2]), half(v[3])); } break;
        case FK_R32F: for (UINT x = 0; x < w; x++) { float f; memcpy(&f, p + x * 4, 4); o[x] = pack(f, 0, 0, 1); } break;
        case FK_R16F: for (UINT x = 0; x < w; x++) { u16 v; memcpy(&v, p + x * 2, 2); o[x] = pack(half(v), 0, 0, 1); } break;
        case FK_RG16F: for (UINT x = 0; x < w; x++) { u16 v[2]; memcpy(v, p + x * 4, 4); o[x] = pack(half(v[0]), half(v[1]), 0, 1); } break;
        case FK_RG32F: for (UINT x = 0; x < w; x++) { float f[2]; memcpy(f, p + x * 8, 8); o[x] = pack(f[0], f[1], 0, 1); } break;
        case FK_RGBA16: for (UINT x = 0; x < w; x++) { const u8 *q = p + x * 8; o[x] = ((u32)q[7] << 24) | ((u32)q[1] << 16) | ((u32)q[3] << 8) | q[5]; } break;
        case FK_R16: for (UINT x = 0; x < w; x++) o[x] = 0xFF000000u | ((u32)p[x * 2 + 1] << 16); break;
        case FK_RGB10A2: for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, p + x * 4, 4); o[x] = (((v >> 30) * 85u) << 24) | (((v >> 2) & 255) << 16) | (((v >> 12) & 255) << 8) | ((v >> 22) & 255); } break;
        case FK_D24S8: for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, p + x * 4, 4); o[x] = (v << 8) | (v >> 24); } break;      /* D24 in the low bits, S8 on top */
        case FK_D32F: for (UINT x = 0; x < w; x++) { float f; memcpy(&f, p + x * 4, 4); o[x] = pgl_z24(f) << 8; } break;
        case FK_D16: for (UINT x = 0; x < w; x++) { u32 v = p[x * 2] | ((u32)p[x * 2 + 1] << 8); o[x] = ((v << 8) | (v >> 8)) << 8; } break;
        }
    }
}

void d3d11_from_image(const d3d11_fmt *fi, const u32 *src, u8 *dst, UINT pitch, UINT w, UINT h)
{
    if (fi->block) { memset(dst, 0, (size_t)pitch * ((h + 3) / 4)); return; }      /* no encoder: compressed textures read back as zero blocks */
    for (UINT y = 0; y < h; y++) {
        const u32 *s = src + (size_t)y * w;
        u8 *p = dst + (size_t)y * pitch;
        for (UINT x = 0; x < w; x++) {
            u32 v = s[x], a = v >> 24, r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
            float fr = (float)r * (1.0f / 255.0f), fg = (float)g * (1.0f / 255.0f), fb = (float)b * (1.0f / 255.0f), fa = (float)a * (1.0f / 255.0f);
            switch (fi->kind) {
            case FK_BGRA: case FK_BGRX: memcpy(p + x * 4, &v, 4); break;
            case FK_RGBA: { u32 o = (v & 0xFF00FF00u) | (b << 16) | r; memcpy(p + x * 4, &o, 4); break; }
            case FK_R8: p[x] = (u8)r; break;
            case FK_A8: p[x] = (u8)a; break;
            case FK_RG8: p[x * 2] = (u8)r; p[x * 2 + 1] = (u8)g; break;
            case FK_B5G6R5: { u32 o = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); p[x * 2] = (u8)o; p[x * 2 + 1] = (u8)(o >> 8); break; }
            case FK_B5G5R5A1: { u32 o = ((a >> 7) << 15) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3); p[x * 2] = (u8)o; p[x * 2 + 1] = (u8)(o >> 8); break; }
            case FK_RGBA32F: { float f[4] = { fr, fg, fb, fa }; memcpy(p + x * 16, f, 16); break; }
            case FK_RGBA16F: { u16 o[4] = { to_half(fr), to_half(fg), to_half(fb), to_half(fa) }; memcpy(p + x * 8, o, 8); break; }
            case FK_R32F: memcpy(p + x * 4, &fr, 4); break;
            case FK_R16F: { u16 o = to_half(fr); memcpy(p + x * 2, &o, 2); break; }
            case FK_RG16F: { u16 o[2] = { to_half(fr), to_half(fg) }; memcpy(p + x * 4, o, 4); break; }
            case FK_RG32F: { float f[2] = { fr, fg }; memcpy(p + x * 8, f, 8); break; }
            case FK_RGBA16: { u16 o[4] = { (u16)(r * 257), (u16)(g * 257), (u16)(b * 257), (u16)(a * 257) }; memcpy(p + x * 8, o, 8); break; }
            case FK_R16: { u16 o = (u16)(r * 257); memcpy(p + x * 2, &o, 2); break; }
            case FK_RGB10A2: { u32 o = ((a >> 6) << 30) | ((b * 1023 / 255) << 20) | ((g * 1023 / 255) << 10) | (r * 1023 / 255); memcpy(p + x * 4, &o, 4); break; }
            case FK_D24S8: { u32 o = (v >> 8) | (v << 24); memcpy(p + x * 4, &o, 4); break; }
            case FK_D32F: { float f = (float)(v >> 8) * (1.0f / 16777215.0f); memcpy(p + x * 4, &f, 4); break; }
            case FK_D16: { u16 o = (u16)(v >> 16); memcpy(p + x * 2, &o, 2); break; }
            }
        }
    }
}
