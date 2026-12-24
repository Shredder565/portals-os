/*
 * ttf.h - Portals' own TrueType reader and rasteriser (no FreeType).
 *
 * Reads TrueType fonts with glyf outlines (.ttf, and one face of a .ttc):
 * cmap formats 4 (BMP) and 12 (all of Unicode), head/hhea/maxp/OS2/name,
 * hmtx, loca + glyf with composite glyphs (offsets, scale, x/y scale,
 * 2x2 matrix), the kern table (format 0, horizontal). Outlines are turned
 * into line segments (quadratic Beziers flattened adaptively) and drawn by
 * an exact-area coverage rasteriser (signed area accumulation, the
 * technique of font-rs / stb_truetype 2): 8-bit anti-aliased coverage,
 * no hinting. Synthetic bold (outline embolden) and oblique (shear) for
 * faces without those styles.
 *
 * Not done (documented): CFF/OpenType PostScript outlines, hinting
 * (bytecode), vertical metrics (GSUB/GPOS shaping: shape.h),
 * colour glyphs, variable fonts.
 *
 * Freestanding: the only dependencies are memset/memcpy and the allocator
 * hooks TTF_ALLOC/TTF_FREE, which the includer defines before including
 * ttf.c (kernel: kmalloc/kfree; host tests: malloc/free).
 */
#ifndef PORTALS_TTF_H
#define PORTALS_TTF_H

typedef struct ttf_face {
    const unsigned char *data;
    unsigned int size;
    unsigned int glyf, loca, hmtx, kern, cmap_sub;   /* table offsets (0 = absent) */
    unsigned int gsub, gpos, gdef;                   /* OpenType layout (shape.c) */
    int cmap_format;                                 /* 4 or 12 */
    int loca_long, num_glyphs, num_hmetrics, upem;
    int ascender, descender, line_gap;               /* hhea */
    int win_ascent, win_descent;                     /* OS/2 (hhea values if no OS/2) */
    int typo_ascender, typo_descender, typo_line_gap;
    int x_avg_char_width, weight, x_height, cap_height;
    int fs_selection, mac_style, panose_proportion;  /* panose[3]: 9 = monospaced */
    int underline_pos, underline_thick;              /* post */
    int is_fixed_pitch;                              /* post */
    int xmin, ymin, xmax, ymax;                      /* head */
    int max_adv;                                     /* hhea advanceWidthMax */
    char family[64], style[32], full[96];            /* name table, UTF-8 */
} ttf_face;

/* Load face `index` of a .ttf (index 0) or .ttc. The data must stay in
 * memory while the face is used. Returns 0 on success, < 0 if the file is
 * not a TrueType font with glyf outlines. */
int  ttf_load(ttf_face *f, const unsigned char *data, unsigned int size, int index);
int  ttf_face_count(const unsigned char *data, unsigned int size);
/* Unicode code point -> glyph index (0 = .notdef: not in the font). */
unsigned int ttf_glyph(const ttf_face *f, unsigned int cp);
/* Advance width and left side bearing in font units. */
void ttf_hmetrics(const ttf_face *f, unsigned int glyph, int *advance, int *lsb);
/* Kerning between two glyphs (kern table format 0), font units; 0 if none. */
int  ttf_kerning(const ttf_face *f, unsigned int left, unsigned int right);
int  ttf_kern_pairs(const ttf_face *f);              /* number of pairs (for GetKerningPairs) */
int  ttf_kern_pair(const ttf_face *f, int i, unsigned int *left, unsigned int *right, int *value);

/* A rendered glyph: w x h coverage bytes (0..255), row 0 at the top. The
 * bitmap's top-left corner is at (left, -top) relative to the pen position
 * on the baseline (y grows down on the screen: top = rows above the
 * baseline). */
typedef struct {
    int w, h, left, top;
    unsigned char *cov;          /* TTF_ALLOC'd; ttf_free_bitmap */
} ttf_bitmap;

/* Render glyph at `scale` pixels per font unit (= pixel size / upem).
 * shear: x += shear * y (oblique: 0.2); embolden: extra stroke width in
 * pixels (synthetic bold: about em/24); dx: sub-pixel x offset 0..1.
 * Returns 0 on success (an empty glyph such as the space gives w = h = 0). */
int  ttf_render(const ttf_face *f, unsigned int glyph, float scale, float shear, float embolden, float dx, ttf_bitmap *out);
void ttf_free_bitmap(ttf_bitmap *b);

/* The outline as line segments (for tests and tools): calls fn per segment
 * in pixel coordinates (y up), returns the number of segments. */
int  ttf_outline(const ttf_face *f, unsigned int glyph, float scale,
                 void (*fn)(void *ctx, float x0, float y0, float x1, float y1), void *ctx);
#endif
