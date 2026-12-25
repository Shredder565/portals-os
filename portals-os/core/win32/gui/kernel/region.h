/*
 * region.h - regions as lists of rectangles, for clipping, update regions, window regions and HRGN objects.
 *
 * The rectangles are in bands: sorted by top, then left; the rectangles of a band have the same top and bottom, do not
 * touch each other, and two bands that follow each other directly are not the same (as RGNDATA on Windows). So a region
 * has exactly one form, and comparing the lists compares the regions.
 */
#ifndef PORTALS_REGION_H
#define PORTALS_REGION_H

#ifdef REGION_HOST_TEST                 /* tests/gui/regiontest.c */
#include <stdlib.h>
#include <string.h>
typedef struct { int l, t, r, b; } rect_t;
static inline int r_empty(const rect_t *r) { return r->r <= r->l || r->b <= r->t; }
#define kg_alloc malloc
#define kg_free free
#endif

typedef struct { int n, cap; rect_t *r; } rgn_t;           /* all zero = the empty region */
enum { RGN_AND_ = 1, RGN_OR_, RGN_XOR_, RGN_DIFF_, RGN_COPY_ };
#define RGN_MAX (1 << 20)               /* rectangles in one region */

void   rgn_free(rgn_t *a);                                 /* -> empty */
int    rgn_rect(rgn_t *a, rect_t r);                       /* a = r. All of these: 0, or -1 without memory (a is not changed) */
int    rgn_copy(rgn_t *d, const rgn_t *s);
int    rgn_op(rgn_t *d, const rgn_t *a, const rgn_t *b, int op);     /* d may be a or b */
int    rgn_op_rect(rgn_t *d, const rgn_t *a, rect_t b, int op);
int    rgn_from_rects(rgn_t *d, const rect_t *r, int n);   /* any rectangles, in any order: their union */
void   rgn_offset(rgn_t *a, int dx, int dy);
rect_t rgn_box(const rgn_t *a);
int    rgn_type(const rgn_t *a);                           /* NULLREGION 1, SIMPLEREGION 2, COMPLEXREGION 3 */
int    rgn_has(const rgn_t *a, int x, int y);
int    rgn_meets(const rgn_t *a, rect_t r);
int    rgn_same(const rgn_t *a, const rgn_t *b);
#endif
