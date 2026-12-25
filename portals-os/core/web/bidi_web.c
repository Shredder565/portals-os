/* bidi_web.c - the text direction code of our GDI (win32/gui/font/bidi.c) for the web engine, with malloc */
#include <stdlib.h>
#define BIDI_ALLOC(n) malloc(n)
#define BIDI_FREE(p) free(p)
#include "../win32/gui/font/bidi.c"
