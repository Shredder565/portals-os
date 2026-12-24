/*
 * d3d9_fmt.c - D3DFORMATs and their conversion to and from the driver's
 * BGRA8 (0xAARRGGBB) images, DXT1/3/5 decoding, and the scaled copy behind
 * StretchRect and Present. Shared with d3d11.dll for the DXT / BC blocks.
 */
#include "d3d9_priv.h"

static const d3d9_fmt_info formats[] = {
    { D3DFMT_A8R8G8B8, 4, 0, 1, 0, "A8R8G8B8" }, { D3DFMT_X8R8G8B8, 4, 0, 0, 0, "X8R8G8B8" }, { D3DFMT_R8G8B8, 3, 0, 0, 0, "R8G8B8" },
    { D3DFMT_A8B8G8R8, 4, 0, 1, 0, "A8B8G8R8" }, { D3DFMT_X8B8G8R8, 4, 0, 0, 0, "X8B8G8R8" },
    { D3DFMT_R5G6B5, 2, 0, 0, 0, "R5G6B5" }, { D3DFMT_X1R5G5B5, 2, 0, 0, 0, "X1R5G5B5" }, { D3DFMT_A1R5G5B5, 2, 0, 1, 0, "A1R5G5B5" },
    { D3DFMT_A4R4G4B4, 2, 0, 1, 0, "A4R4G4B4" }, { D3DFMT_X4R4G4B4, 2, 0, 0, 0, "X4R4G4B4" },
    { D3DFMT_A8, 1, 0, 1, 0, "A8" }, { D3DFMT_L8, 1, 0, 0, 0, "L8" }, { D3DFMT_A8L8, 2, 0, 1, 0, "A8L8" },
    { D3DFMT_DXT1, 8, 0, 1, 1, "DXT1" }, { D3DFMT_DXT2, 16, 0, 1, 1, "DXT2" }, { D3DFMT_DXT3, 16, 0, 1, 1, "DXT3" },
    { D3DFMT_DXT4, 16, 0, 1, 1, "DXT4" }, { D3DFMT_DXT5, 16, 0, 1, 1, "DXT5" },
    { D3DFMT_D24S8, 4, 1, 0, 0, "D24S8" }, { D3DFMT_D24X8, 4, 1, 0, 0, "D24X8" }, { D3DFMT_D16, 2, 1, 0, 0, "D16" }, { D3DFMT_D32, 4, 1, 0, 0, "D32" },
    { D3DFMT_D15S1, 2, 1, 0, 0, "D15S1" }, { D3DFMT_D24X4S4, 4, 1, 0, 0, "D24X4S4" }, { D3DFMT_D16_LOCKABLE, 2, 1, 0, 0, "D16_LOCKABLE" },
};

const d3d9_fmt_info *d3d9_format(D3DFORMAT f)
{
    for (size_t i = 0; i < PGL_COUNT(formats); i++) if (formats[i].fmt == f) return &formats[i];
    return NULL;
}
UINT d3d9_pitch(const d3d9_fmt_info *fi, UINT w) { return fi->block ? ((w + 3) / 4) * fi->bpp : (w * fi->bpp + 3) & ~3u; }
UINT d3d9_rows(const d3d9_fmt_info *fi, UINT h) { return fi->block ? (h + 3) / 4 : h; }

#include "dxt.h"
#define dxt_block pgl_dxt_block
static inline u32 x5(u32 v) { return (v << 3) | (v >> 2); }
static inline u32 x6(u32 v) { return (v << 2) | (v >> 4); }
static inline u32 x4(u32 v) { return (v << 4) | v; }

void d3d9_to_bgra(const d3d9_fmt_info *fi, const u8 *src, UINT pitch, u32 *dst, UINT w, UINT h)
{
    if (fi->block) {
        int kind = fi->fmt == D3DFMT_DXT1 ? 1 : (fi->fmt == D3DFMT_DXT2 || fi->fmt == D3DFMT_DXT3) ? 3 : 5;
        for (UINT by = 0; by < (h + 3) / 4; by++) for (UINT bx = 0; bx < (w + 3) / 4; bx++) {
            u32 px[16];
            dxt_block(src + (size_t)by * pitch + (size_t)bx * fi->bpp, kind, px);
            for (UINT y = 0; y < 4 && by * 4 + y < h; y++) for (UINT x = 0; x < 4 && bx * 4 + x < w; x++) dst[(size_t)(by * 4 + y) * w + bx * 4 + x] = px[y * 4 + x];
        }
        return;
    }
    for (UINT y = 0; y < h; y++) {
        const u8 *s = src + (size_t)y * pitch;
        u32 *d = dst + (size_t)y * w;
        switch (fi->fmt) {
        case D3DFMT_A8R8G8B8: memcpy(d, s, (size_t)w * 4); break;
        case D3DFMT_X8R8G8B8: for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, s + x * 4, 4); d[x] = v | 0xFF000000u; } break;
        case D3DFMT_R8G8B8: for (UINT x = 0; x < w; x++) d[x] = 0xFF000000u | ((u32)s[x * 3 + 2] << 16) | ((u32)s[x * 3 + 1] << 8) | s[x * 3]; break;
        case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8:
            for (UINT x = 0; x < w; x++) { u32 v; memcpy(&v, s + x * 4, 4); d[x] = (v & 0xFF00FF00u) | ((v >> 16) & 255) | ((v & 255) << 16) | (fi->alpha ? 0 : 0xFF000000u); }
            break;
        case D3DFMT_R5G6B5: for (UINT x = 0; x < w; x++) { u32 v = (u32)s[x * 2] | ((u32)s[x * 2 + 1] << 8); d[x] = 0xFF000000u | (x5(v >> 11) << 16) | (x6((v >> 5) & 63) << 8) | x5(v & 31); } break;
        case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5:
            for (UINT x = 0; x < w; x++) { u32 v = (u32)s[x * 2] | ((u32)s[x * 2 + 1] << 8); d[x] = ((fi->alpha && !(v & 0x8000)) ? 0 : 0xFF000000u) | (x5((v >> 10) & 31) << 16) | (x5((v >> 5) & 31) << 8) | x5(v & 31); }
            break;
        case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
            for (UINT x = 0; x < w; x++) { u32 v = (u32)s[x * 2] | ((u32)s[x * 2 + 1] << 8); d[x] = (fi->alpha ? x4(v >> 12) << 24 : 0xFF000000u) | (x4((v >> 8) & 15) << 16) | (x4((v >> 4) & 15) << 8) | x4(v & 15); }
            break;
        case D3DFMT_A8: for (UINT x = 0; x < w; x++) d[x] = (u32)s[x] << 24; break;
        case D3DFMT_L8: for (UINT x = 0; x < w; x++) d[x] = 0xFF000000u | ((u32)s[x] * 0x010101u); break;
        case D3DFMT_A8L8: for (UINT x = 0; x < w; x++) d[x] = ((u32)s[x * 2 + 1] << 24) | ((u32)s[x * 2] * 0x010101u); break;
        default: memset(d, 0, (size_t)w * 4); break;
        }
    }
}

void d3d9_from_bgra(const d3d9_fmt_info *fi, const u32 *src, u8 *dst, UINT pitch, UINT w, UINT h)
{
    if (fi->block) return;                   /* compressed surfaces keep what the program wrote */
    for (UINT y = 0; y < h; y++) {
        const u32 *s = src + (size_t)y * w;
        u8 *d = dst + (size_t)y * pitch;
        for (UINT x = 0; x < w; x++) {
            u32 v = s[x], a = v >> 24, r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255, o;
            switch (fi->fmt) {
            case D3DFMT_A8R8G8B8: memcpy(d + x * 4, &v, 4); break;
            case D3DFMT_X8R8G8B8: o = v | 0xFF000000u; memcpy(d + x * 4, &o, 4); break;
            case D3DFMT_R8G8B8: d[x * 3] = (u8)b; d[x * 3 + 1] = (u8)g; d[x * 3 + 2] = (u8)r; break;
            case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: o = ((fi->alpha ? a : 255u) << 24) | (b << 16) | (g << 8) | r; memcpy(d + x * 4, &o, 4); break;
            case D3DFMT_R5G6B5: o = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); d[x * 2] = (u8)o; d[x * 2 + 1] = (u8)(o >> 8); break;
            case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: o = ((!fi->alpha || a >= 128) ? 0x8000u : 0) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3); d[x * 2] = (u8)o; d[x * 2 + 1] = (u8)(o >> 8); break;
            case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4: o = ((fi->alpha ? a >> 4 : 15u) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4); d[x * 2] = (u8)o; d[x * 2 + 1] = (u8)(o >> 8); break;
            case D3DFMT_A8: d[x] = (u8)a; break;
            case D3DFMT_L8: d[x] = (u8)r; break;
            case D3DFMT_A8L8: d[x * 2] = (u8)r; d[x * 2 + 1] = (u8)a; break;
            default: break;
            }
        }
    }
}

/* dst[dr] = src[sr], scaled; rows top first; rectangles must lie inside their images */
void d3d9_stretch(const u32 *src, int sw, int sh, const RECT *sr, u32 *dst, int dw, int dh, const RECT *dr, int linear)
{
    int sx0 = sr->left, sy0 = sr->top, sW = sr->right - sr->left, sH = sr->bottom - sr->top;
    int dx0 = dr->left, dy0 = dr->top, dW = dr->right - dr->left, dH = dr->bottom - dr->top;
    (void)dh;
    if (sW <= 0 || sH <= 0 || dW <= 0 || dH <= 0) return;
    if (sW == dW && sH == dH) { for (int y = 0; y < dH; y++) memmove(dst + (size_t)(dy0 + y) * dw + dx0, src + (size_t)(sy0 + y) * sw + sx0, (size_t)dW * 4); return; }
    for (int y = 0; y < dH; y++) {
        u32 *o = dst + (size_t)(dy0 + y) * dw + dx0;
        if (!linear) {
            int sy = sy0 + (int)(((s64)y * sH + sH / 2) / dH);
            if (sy >= sy0 + sH) sy = sy0 + sH - 1;
            const u32 *row = src + (size_t)sy * sw;
            for (int x = 0; x < dW; x++) { int sx = sx0 + (int)(((s64)x * sW + sW / 2) / dW); if (sx >= sx0 + sW) sx = sx0 + sW - 1; o[x] = row[sx]; }
            continue;
        }
        float fy = ((float)y + 0.5f) * (float)sH / (float)dH - 0.5f;
        int y0 = (int)pgl_floor(fy);
        float wy = fy - (float)y0;
        int ya = PGL_CLAMP(y0, 0, sH - 1) + sy0, yb = PGL_CLAMP(y0 + 1, 0, sH - 1) + sy0;
        const u32 *ra = src + (size_t)ya * sw, *rb = src + (size_t)yb * sw;
        for (int x = 0; x < dW; x++) {
            float fx = ((float)x + 0.5f) * (float)sW / (float)dW - 0.5f;
            int x0 = (int)pgl_floor(fx);
            float wx = fx - (float)x0;
            int xa = PGL_CLAMP(x0, 0, sW - 1) + sx0, xb = PGL_CLAMP(x0 + 1, 0, sW - 1) + sx0;
            u32 p00 = ra[xa], p10 = ra[xb], p01 = rb[xa], p11 = rb[xb], out = 0;
            for (int sft = 0; sft < 32; sft += 8) {
                float top = (float)((p00 >> sft) & 255) * (1 - wx) + (float)((p10 >> sft) & 255) * wx, bot = (float)((p01 >> sft) & 255) * (1 - wx) + (float)((p11 >> sft) & 255) * wx;
                out |= (u32)(top * (1 - wy) + bot * wy + 0.5f) << sft;
            }
            o[x] = out;
        }
    }
}
