/* shaping.c - win32/gui/font's TrueType reader, bidirectional algorithm and OpenType shaper for dwrite.dll: the sources that
 * the kernel's GDI text uses, with the C runtime's memory. */
#include <stdlib.h>
#include <string.h>
#pragma GCC diagnostic ignored "-Wunused-function"
#define TTF_ALLOC(n) malloc((size_t)(n))
#define TTF_FREE(p) free(p)
#define BIDI_ALLOC(n) malloc((size_t)(n))
#define BIDI_FREE(p) free(p)
#include "../gui/font/bidi.c"
#include "../gui/font/ttf.c"
#include "../gui/font/shape.c"
