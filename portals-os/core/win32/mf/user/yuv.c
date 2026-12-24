/*
 * yuv.c - YUV 4:2:0 pictures of the H.264 decoder to BGRX: BT.601 or BT.709,
 * limited or full range, SSE2. Chroma samples are repeated (2x2).
 */
#include "codec.h"
#if PORTALS_H264
#define _MM_MALLOC_H_INCLUDED 1
#define __MM_MALLOC_H 1
#include <emmintrin.h>

void yuv420_to_bgrx(const h264_pic_t *p, u8 *out, int stride)
{
    /* Y, V->R, U->G, V->G, U->B in 1/8192 */
    static const s16 k[4][5] = { { 9539, 13075, 3209, 6660, 16525 }, { 9539, 14686, 1747, 4366, 17305 }, { 8192, 11485, 2819, 5850, 14516 }, { 8192, 12901, 1535, 3835, 15201 } };
    const int hd = p->matrix == 1 || (p->matrix != 5 && p->matrix != 6 && p->matrix != 4 && p->height >= 720);
    const s16 *c = k[(p->full_range ? 2 : 0) + hd];
    const __m128i cy = _mm_set1_epi16(c[0]), rv = _mm_set1_epi16(c[1]), gu = _mm_set1_epi16(c[2]), gv = _mm_set1_epi16(c[3]), bu = _mm_set1_epi16(c[4]),
                  oy = _mm_set1_epi16(p->full_range ? 0 : 16), oc = _mm_set1_epi16(128), z = _mm_setzero_si128(), r8 = _mm_set1_epi16(8), al = _mm_set1_epi8(-1);
    for (int y = 0; y < p->height; y++) {
        const u8 *Y = p->y + y * p->ystride, *U = p->u + (y >> 1) * p->cstride, *V = p->v + (y >> 1) * p->cstride;
        u8 *d = out + (s64)y * stride;
        for (int x = 0; x < p->width; x += 16) {
            u8 tY[16], tC[2][8], tD[64];
            const u8 *sy = Y + x, *su = U + (x >> 1), *sv = V + (x >> 1);
            u8 *o = d + 4 * x;
            const int left = p->width - x;
            if (left < 16) {                                             /* the last columns through small buffers */
                memset(tY, 0, 16); memset(tC, 128, 16);
                memcpy(tY, sy, (size_t)left); memcpy(tC[0], su, (size_t)(left + 1) / 2); memcpy(tC[1], sv, (size_t)(left + 1) / 2);
                sy = tY; su = tC[0]; sv = tC[1]; o = tD;
            }
            __m128i yy = _mm_loadu_si128((const __m128i *)sy);
            __m128i u = _mm_slli_epi16(_mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)su), z), oc), 7);
            __m128i v = _mm_slli_epi16(_mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)sv), z), oc), 7);
            __m128i R = _mm_mulhi_epi16(v, rv), G = _mm_add_epi16(_mm_mulhi_epi16(u, gu), _mm_mulhi_epi16(v, gv)), B = _mm_mulhi_epi16(u, bu);
            __m128i l = _mm_add_epi16(_mm_mulhi_epi16(_mm_slli_epi16(_mm_subs_epi16(_mm_unpacklo_epi8(yy, z), oy), 7), cy), r8);
            __m128i h = _mm_add_epi16(_mm_mulhi_epi16(_mm_slli_epi16(_mm_subs_epi16(_mm_unpackhi_epi8(yy, z), oy), 7), cy), r8);
#define PAIR(op, C) _mm_packus_epi16(_mm_srai_epi16(op(l, _mm_unpacklo_epi16(C, C)), 4), _mm_srai_epi16(op(h, _mm_unpackhi_epi16(C, C)), 4))
            __m128i r = PAIR(_mm_add_epi16, R), g = PAIR(_mm_sub_epi16, G), b = PAIR(_mm_add_epi16, B);
#undef PAIR
            __m128i bg0 = _mm_unpacklo_epi8(b, g), bg1 = _mm_unpackhi_epi8(b, g), ra0 = _mm_unpacklo_epi8(r, al), ra1 = _mm_unpackhi_epi8(r, al);
            _mm_storeu_si128((__m128i *)o, _mm_unpacklo_epi16(bg0, ra0)); _mm_storeu_si128((__m128i *)(o + 16), _mm_unpackhi_epi16(bg0, ra0));
            _mm_storeu_si128((__m128i *)(o + 32), _mm_unpacklo_epi16(bg1, ra1)); _mm_storeu_si128((__m128i *)(o + 48), _mm_unpackhi_epi16(bg1, ra1));
            if (left < 16) memcpy(d + 4 * x, tD, (size_t)left * 4);
        }
    }
}
#endif
