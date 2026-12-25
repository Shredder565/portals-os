/* codecs.h - the picture formats behind windowscodecs.dll, plain C: pictures are 0xAARRGGBB with straight alpha, top row first, from malloc. */
#ifndef PORTALS_WINCODEC_CODECS_H
#define PORTALS_WINCODEC_CODECS_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { PIC_BGRA, PIC_BGRX, PIC_BGR, PIC_GRAY };            /* what the file held: with alpha, 32 bits without, 24 bits, greys */
typedef struct { int w, h, kind; double dpix, dpiy; uint32_t *px; } picture;
/* 0, or -1: damaged or a kind that is not read */
int pic_png(const uint8_t *p, uint32_t n, picture *o);     /* win32/gui/user/png.c */
int pic_jpeg(const uint8_t *p, uint32_t n, picture *o);    /* win32/mf/user/jpegdec.c */
int pic_bmp(const uint8_t *p, uint32_t n, picture *o);     /* here: 1, 4, 8, 16, 24, 32 bits; no RLE */
/* a PNG file of rows of bytes (channels 1 grey, 3 RGB, 4 RGBA; pitch bytes from row to row). malloc'd, NULL without memory */
uint8_t *png_encode(const uint8_t *rows, int w, int h, int channels, size_t pitch, double dpix, double dpiy, size_t *size);
/* zlib-wrapped DEFLATE: hash chains and the fixed codes */
uint8_t *zlib_pack(const uint8_t *p, size_t n, size_t *size);
#ifdef __cplusplus
}
#endif
#endif
