/*
 * bidi.h - the Unicode Bidirectional Algorithm (UAX #9, Unicode 15.1),
 * written for Portals. Freestanding: memset/memcpy and the BIDI_ALLOC /
 * BIDI_FREE hooks the includer defines.
 */
#ifndef PORTALS_BIDI_H
#define PORTALS_BIDI_H

/* properties (uctab.h) */
int bidi_class(unsigned int cp);                    /* BC_* */
unsigned int bidi_mirror(unsigned int cp);          /* the mirror image, or cp itself */
int uc_combining(unsigned int cp);                  /* canonical combining class, 255 for a mark of class 0, 0 for everything else */
int uc_joining(unsigned int cp);                    /* 0 none, 1 right, 2 left, 3 both sides, 4 join causing, 5 transparent */
unsigned int uc_compose(unsigned int a, unsigned int b);                       /* 0: no such character */
int uc_decompose(unsigned int cp, unsigned int *a, unsigned int *b);

/* The embedding level of each of the n characters of one paragraph, on one line
 * (rules P2-L1). base: 0 left-to-right, 1 right-to-left, 2 from the text (P2, P3), else
 * left-to-right. cps may be NULL if cls gives the bidi classes. Returns the paragraph
 * level, or -1 without memory. */
int bidi_levels(const unsigned int *cps, const unsigned char *cls, int n, int base, unsigned char *levels);
/* Rule L2: order[k] = the logical index of the k-th item from the left. */
void bidi_reorder(const unsigned char *levels, int n, int *order);
#endif
