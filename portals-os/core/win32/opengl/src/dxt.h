/*
 * dxt.h - S3TC / DXT / BC1-3 block decoding, shared by d3d9.dll (D3DFMT_DXT1-5) and d3d11.dll
 * (DXGI_FORMAT_BC1/2/3): one 4x4 block -> 16 BGRA8 pixels (0xAARRGGBB), row by row.
 */
#ifndef PGL_DXT_H
#define PGL_DXT_H
#include "pgl.h"

static inline u32 pgl_dxt_x5(u32 v) { return (v << 3) | (v >> 2); }
static inline u32 pgl_dxt_x6(u32 v) { return (v << 2) | (v >> 4); }
static inline u32 pgl_dxt_x4(u32 v) { return (v << 4) | v; }

/* one DXT block -> 16 BGRA pixels; kind: 1 DXT1, 3 DXT2/3 (explicit alpha), 5 DXT4/5 (interpolated alpha) */
static inline void pgl_dxt_block(const u8 *b, int kind, u32 out[16])
{
    const u8 *cb = kind == 1 ? b : b + 8;
    u32 c0 = (u32)cb[0] | ((u32)cb[1] << 8), c1 = (u32)cb[2] | ((u32)cb[3] << 8), bits = (u32)cb[4] | ((u32)cb[5] << 8) | ((u32)cb[6] << 16) | ((u32)cb[7] << 24);
    u32 r[4], g[4], bl[4], a[4] = { 255, 255, 255, 255 };
    r[0] = pgl_dxt_x5(c0 >> 11); g[0] = pgl_dxt_x6((c0 >> 5) & 63); bl[0] = pgl_dxt_x5(c0 & 31);
    r[1] = pgl_dxt_x5(c1 >> 11); g[1] = pgl_dxt_x6((c1 >> 5) & 63); bl[1] = pgl_dxt_x5(c1 & 31);
    if (c0 > c1 || kind != 1) {
        r[2] = (2 * r[0] + r[1] + 1) / 3; g[2] = (2 * g[0] + g[1] + 1) / 3; bl[2] = (2 * bl[0] + bl[1] + 1) / 3;
        r[3] = (r[0] + 2 * r[1] + 1) / 3; g[3] = (g[0] + 2 * g[1] + 1) / 3; bl[3] = (bl[0] + 2 * bl[1] + 1) / 3;
    } else {
        r[2] = (r[0] + r[1]) / 2; g[2] = (g[0] + g[1]) / 2; bl[2] = (bl[0] + bl[1]) / 2;
        r[3] = g[3] = bl[3] = 0; a[3] = 0;
    }
    u32 al[8];
    u64 abits = 0;
    if (kind == 5) {
        al[0] = b[0]; al[1] = b[1];
        if (al[0] > al[1]) for (u32 i = 1; i < 7; i++) al[i + 1] = ((7 - i) * al[0] + i * al[1] + 3) / 7;
        else { for (u32 i = 1; i < 5; i++) al[i + 1] = ((5 - i) * al[0] + i * al[1] + 2) / 5; al[6] = 0; al[7] = 255; }
        for (int i = 0; i < 6; i++) abits |= (u64)b[2 + i] << (8 * i);
    }
    for (int i = 0; i < 16; i++) {
        u32 k = (bits >> (2 * i)) & 3, av = a[k];
        if (kind == 3) av = pgl_dxt_x4((u32)(b[i / 2] >> ((i & 1) * 4)) & 15);
        else if (kind == 5) av = al[(abits >> (3 * i)) & 7];
        out[i] = (av << 24) | (r[k] << 16) | (g[k] << 8) | bl[k];
    }
}

#endif
