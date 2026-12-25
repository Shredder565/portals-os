/*
 * png.c - a PNG reader (ISO/IEC 15948): every colour type and bit depth (16 bits are cut to 8), interlaced pictures, tRNS.
 * The inflater is the one of net/http. Chunks' CRCs are checked, sizes are bounded before anything is allocated.
 * Tested and fuzzed on the build machine: tests/gui/pngtest.c.
 */
#ifdef PNG_HOST_TEST
#include "../../../tests/gui/pnghost.h"
#elif defined(PORTALS_PLAIN_DLL)                            /* windowscodecs.dll (win32/wincodec), with a C runtime */
#include <stdlib.h>
#include "../../../net/tls/port.h"
#define PNG_ALLOC malloc
#define PNG_FREE free
#else
#include "../../../src/user/user.h"
#define PNG_ALLOC proc_alloc
#define PNG_FREE proc_free
#endif
#include "../../../net/http/inflate.h"
#include "png.h"

static u32 be(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
typedef struct { const u8 *p; u32 size, at, left; } idat;  /* the IDAT chunks one after the other; at: the next chunk */
static int pull(void *ctx, u8 *buf, int max)
{
    idat *s = ctx;
    while (!s->left) {
        if (s->size - s->at < 12 || memcmp(s->p + s->at + 4, "IDAT", 4)) return 0;
        s->left = be(s->p + s->at);
        s->at += 8;
        if (!s->left) s->at += 4;
    }
    u32 n = s->left < (u32)max ? s->left : (u32)max;
    memcpy(buf, s->p + s->at, n);
    s->at += n; s->left -= n;
    if (!s->left) s->at += 4;                              /* the CRC (checked before) */
    return (int)n;
}
static int read_all(inflater *z, u8 *b, u32 n) { while (n) { const int k = inflate_read(z, b, n > 65536 ? 65536 : (int)n); if (k <= 0) return -1; b += k; n -= (u32)k; } return 0; }

int png_decode(const u8 *p, u32 size, int max, int *w, int *h, u32 **px)
{
    static const u8 sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    *px = NULL;
    if (size < 8 + 25 || memcmp(p, sig, 8) || be(p + 8) != 13 || memcmp(p + 12, "IHDR", 4) || crc32_update(0, p + 12, 17) != be(p + 29)) return -1;
    const u32 W = be(p + 16), H = be(p + 20);
    const int bits = p[24], type = p[25], lace = p[28];
    if (!W || !H || W > (u32)max || H > (u32)max || p[26] || p[27] || lace > 1) return -1;
    const int ch = type == 0 || type == 3 ? 1 : type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 0;
    if (!ch || (bits != 8 && !(bits == 16 && type != 3) && !((bits == 1 || bits == 2 || bits == 4) && (type == 0 || type == 3)))) return -1;
    u32 pal[256];
    int npal = 0, key = 0;
    u32 kr = 0, kg = 0, kb = 0;
    for (int i = 0; i < 256; i++) pal[i] = 0xFF000000u;
    idat s = { p, size, 0, 0 };
    for (u32 at = 33; ; ) {                                /* the chunks before the picture; all IDATs must be whole */
        if (size - at < 12 || at > size) return -1;
        const u32 n = be(p + at);
        const u8 *d = p + at + 8;
        if (n > size - at - 12 || crc32_update(0, p + at + 4, n + 4) != be(d + n)) return -1;
        if (!memcmp(d - 4, "IEND", 4)) break;
        if (!memcmp(d - 4, "IDAT", 4)) { if (!s.at) s.at = at; }
        else if (!memcmp(d - 4, "PLTE", 4) && !s.at) { if (n % 3 || n > 768) return -1; npal = (int)n / 3; for (int i = 0; i < npal; i++) pal[i] = 0xFF000000u | (u32)d[3 * i] << 16 | (u32)d[3 * i + 1] << 8 | d[3 * i + 2]; }
        else if (!memcmp(d - 4, "tRNS", 4) && !s.at) {
            if (type == 3) for (u32 i = 0; i < n && i < 256; i++) pal[i] = (pal[i] & 0xFFFFFF) | (u32)d[i] << 24;
            else if (type == 0 && n >= 2) { key = 1; kr = (u32)d[0] << 8 | d[1]; }
            else if (type == 2 && n >= 6) { key = 1; kr = (u32)d[0] << 8 | d[1]; kg = (u32)d[2] << 8 | d[3]; kb = (u32)d[4] << 8 | d[5]; }
        } else if (!(d[-4] & 0x20) && memcmp(d - 4, "PLTE", 4)) return -1;       /* a critical chunk that we do not know */
        at += n + 12;
    }
    if (!s.at || (type == 3 && !npal)) return -1;
    const u32 bpp = (u32)(bits * ch + 7) / 8, row = (W * (u32)(bits * ch) + 7) / 8;
    u32 *out = PNG_ALLOC((size_t)W * H * 4);
    u8 *line = PNG_ALLOC((size_t)row * 2 + 2);
    inflater *z = inflate_new(ZW_ZLIB, pull, &s);
    int ok = out && line && z;
    static const u8 x0[8] = { 0, 4, 0, 2, 0, 1, 0, 0 }, y0[8] = { 0, 0, 4, 0, 2, 0, 1, 0 }, dx[8] = { 8, 8, 4, 4, 2, 2, 1, 1 }, dy[8] = { 8, 8, 8, 4, 4, 2, 2, 1 };
    for (int pass = lace ? 0 : 7; ok && pass < (lace ? 7 : 8); pass++) {
        const u32 X0 = x0[pass], Y0 = y0[pass], DX = dx[pass], DY = dy[pass];
        if (W <= X0 || H <= Y0) continue;
        const u32 pw = (W - X0 + DX - 1) / DX, prow = (pw * (u32)(bits * ch) + 7) / 8;
        u8 *cur_ = line, *prev = line + row + 1;
        memset(line, 0, (size_t)row * 2 + 2);
        for (u32 y = Y0; ok && y < H; y += DY) {
            u8 f;
            if (read_all(z, &f, 1) || f > 4 || read_all(z, cur_, prow)) { ok = 0; break; }
            for (u32 i = 0; i < prow; i++) {               /* the filters of the line */
                const int a = i >= bpp ? cur_[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
                int add = 0;
                if (f == 1) add = a; else if (f == 2) add = b; else if (f == 3) add = (a + b) / 2;
                else if (f == 4) { const int q = a + b - c, pa = q > a ? q - a : a - q, pb = q > b ? q - b : b - q, pc = q > c ? q - c : c - q; add = pa <= pb && pa <= pc ? a : pb <= pc ? b : c; }
                cur_[i] = (u8)(cur_[i] + add);
            }
            for (u32 k = 0; k < pw; k++) {
                u32 v = 0;
                if (bits < 8) {
                    const int q = cur_[k * (u32)bits / 8] >> (8 - bits - (int)(k * (u32)bits % 8)) & ((1 << bits) - 1);
                    v = type == 3 ? pal[q] : ((u32)q == kr && key ? 0 : 0xFF000000u) | (u32)(q * 255 / ((1 << bits) - 1)) * 0x010101;
                } else {
                    const u8 *q = cur_ + k * bpp;
                    const u32 st = (u32)bits / 8;
                    #define SMP(i) (bits == 16 ? (u32)q[(i) * 2] << 8 | q[(i) * 2 + 1] : q[i])
                    if (type == 3) v = pal[q[0]];
                    else if (type == 0) v = (key && SMP(0) == kr ? 0 : 0xFF000000u) | (u32)q[0] * 0x010101;
                    else if (type == 4) v = (u32)q[st] << 24 | (u32)q[0] * 0x010101;
                    else v = (type == 6 ? (u32)q[3 * st] << 24 : key && SMP(0) == kr && SMP(1) == kg && SMP(2) == kb ? 0 : 0xFF000000u) | (u32)q[0] << 16 | (u32)q[st] << 8 | q[2 * st];
                    #undef SMP
                }
                out[(size_t)y * W + X0 + k * DX] = v;
            }
            u8 *t = cur_; cur_ = prev; prev = t;
        }
    }
    if (z) inflate_free(z);
    PNG_FREE(line);
    if (!ok) { PNG_FREE(out); return -1; }
    *w = (int)W; *h = (int)H; *px = out;
    return 0;
}
