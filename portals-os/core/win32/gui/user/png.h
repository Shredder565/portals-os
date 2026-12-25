/* png.h - PNG pictures to straight ARGB (icons and cursors stored as PNG). */
#ifndef PORTALS_PNG_H
#define PORTALS_PNG_H
/* 0 and *px = w * h pixels (0xAARRGGBB, PNG_ALLOC'd), or -1. max: the largest width and height that is accepted */
int png_decode(const unsigned char *p, unsigned int size, int max, int *w, int *h, unsigned int **px);
#endif
