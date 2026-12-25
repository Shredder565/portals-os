/*
 * gen9_tile.c - the Y-major tiling of Intel GPUs: a 4 KB tile is 128 bytes
 * wide and 32 rows high, stored as eight columns of 16 bytes (SKL PRM vol. 5
 * "Memory Views", "Tile-Y").
 */
#include "gen9.h"

#define YOFF(pitch, xb, y) (((y) >> 5) * ((pitch) << 5) + ((xb) >> 7) * 4096u + (((xb) >> 4) & 7) * 512u + ((y) & 31) * 16u + ((xb) & 15))

void gen9_ytile_write(u8 *dst, u32 pitch, int x, int y, int w, int h, const u32 *src, int stride)
{
    for (int r = 0; r < h; r++) {
        const u32 *s = src + (ptrdiff_t)r * stride;
        u32 yy = (u32)(y + r);
        for (int i = 0; i < w; ) {
            u32 xx = (u32)(x + i); int n = 4 - (int)(xx & 3);
            if (n > w - i) n = w - i;
            memcpy(dst + YOFF(pitch, xx * 4, yy), s + i, (size_t)n * 4);
            i += n;
        }
    }
}
void gen9_ytile_read(const u8 *src, u32 pitch, int x, int y, int w, int h, u32 *dst, int stride)
{
    for (int r = 0; r < h; r++) {
        u32 *s = dst + (ptrdiff_t)r * stride;
        u32 yy = (u32)(y + r);
        for (int i = 0; i < w; ) {
            u32 xx = (u32)(x + i); int n = 4 - (int)(xx & 3);
            if (n > w - i) n = w - i;
            memcpy(s + i, src + YOFF(pitch, xx * 4, yy), (size_t)n * 4);
            i += n;
        }
    }
}
