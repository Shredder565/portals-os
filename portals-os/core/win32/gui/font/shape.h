/*
 * shape.h - OpenType text shaping (GSUB, GPOS, GDEF) for Portals: Arabic
 * (joining forms, required and standard ligatures, contextual alternates,
 * cursive attachment, marks), Hebrew, and combining marks for Latin, Greek
 * and Cyrillic. Written from the OpenType specification; compared with
 * HarfBuzz's output in tests/gui/font/shapetest.py.
 *
 * All lookup types of GSUB (1-8) and GPOS (1-9) except device tables and
 * variations. Not done: the scripts that need reordering (Indic, Thai/Lao,
 * Khmer, Myanmar...), Arabic fallback shaping for fonts without GSUB,
 * stretching (stch), language systems other than the default one.
 *
 * Fonts are untrusted: all reads go through ttf.c's bounds-checked
 * accessors, and the work per run is limited.
 */
#ifndef PORTALS_SHAPE_H
#define PORTALS_SHAPE_H
#include "ttf.h"

enum { SHAPE_LATIN, SHAPE_ARABIC, SHAPE_HEBREW, SHAPE_OTHER };           /* scripts */
#define SHAPE_RTL 1
#define SHAPE_ALL 2            /* also kerning and the standard ligatures of Latin text (GDI's TextOut does without them) */

typedef struct {
    unsigned int gid;
    int cluster;               /* index into the text: the first character of the cluster */
    int adv, x, y;             /* advance and offset in font units (y up) */
} shape_glyph;

/* Shape n characters of one script and direction. out (max entries) gets the glyphs in visual
 * order, left to right. Returns their number, or -1 (no memory, or more than max). */
int shape_run(const ttf_face *f, const unsigned int *cps, int n, int script, int flags, shape_glyph *out, int max);
/* SHAPE_* of a character; -1: common (digits, punctuation) or inherited (marks) */
int shape_script(unsigned int cp);
#endif
