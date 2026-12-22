/*
 * ttftest.c - host unit test of win32/gui/font/ttf.c (Portals' TrueType
 * rasteriser). Built and run by ttftest.py, which compares the output with
 * FreeType (through Pillow) and fontTools.
 *
 *   ttftest FONT.ttf SIZE_PX CODEPOINT...   one line per code point:
 *     cp glyph advance_units lsb_units w h left top coverage_sum
 *   ttftest FONT.ttf --info                 metrics and names
 *   ttftest FONT.ttf --pgm SIZE CP OUT.pgm  the coverage bitmap of one glyph
 *   ttftest FONT.ttf --kern A B             kerning of two code points
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TTF_ALLOC(n) malloc(n)
#define TTF_FREE(p) free(p)
#include "../../../win32/gui/font/ttf.c"

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: ttftest FONT SIZE CP...\n"); return 2; }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) { perror(argv[1]); return 2; }
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    unsigned char *d = malloc(n);
    if (fread(d, 1, n, fp) != (size_t)n) return 2;
    fclose(fp);
    ttf_face f;
    int r = ttf_load(&f, d, (unsigned)n, 0);
    if (r) { printf("load failed %d\n", r); return 1; }
    if (!strcmp(argv[2], "--info")) {
        printf("family=%s\nstyle=%s\nfull=%s\nupem=%d\nglyphs=%d\nascender=%d\ndescender=%d\nline_gap=%d\nwin_ascent=%d\nwin_descent=%d\n"
               "avg=%d\nweight=%d\nfixed=%d\nkernpairs=%d\ncmap=%d\n", f.family, f.style, f.full, f.upem, f.num_glyphs, f.ascender,
               f.descender, f.line_gap, f.win_ascent, f.win_descent, f.x_avg_char_width, f.weight, f.is_fixed_pitch, ttf_kern_pairs(&f), f.cmap_format);
        return 0;
    }
    if (!strcmp(argv[2], "--kern")) {
        printf("%d\n", ttf_kerning(&f, ttf_glyph(&f, strtoul(argv[3], 0, 0)), ttf_glyph(&f, strtoul(argv[4], 0, 0))));
        return 0;
    }
    if (!strcmp(argv[2], "--pgm")) {
        float px = (float)atof(argv[3]);
        ttf_bitmap b;
        ttf_render(&f, ttf_glyph(&f, strtoul(argv[4], 0, 0)), px / f.upem, 0, 0, 0, &b);
        FILE *o = fopen(argv[5], "wb");
        fprintf(o, "P5 %d %d 255\n", b.w, b.h);
        fwrite(b.cov, 1, (size_t)b.w * b.h, o);
        fclose(o);
        printf("%d %d %d %d\n", b.w, b.h, b.left, b.top);
        ttf_free_bitmap(&b);
        return 0;
    }
    float px = (float)atof(argv[2]);
    for (int i = 3; i < argc; i++) {
        unsigned cp = strtoul(argv[i], 0, 0), g = ttf_glyph(&f, cp);
        int adv, lsb;
        ttf_hmetrics(&f, g, &adv, &lsb);
        ttf_bitmap b;
        ttf_render(&f, g, px / f.upem, 0, 0, 0, &b);
        long sum = 0;
        for (int k = 0; k < b.w * b.h; k++) sum += b.cov[k];
        printf("%u %u %d %d %d %d %d %d %ld\n", cp, g, adv, lsb, b.w, b.h, b.left, b.top, sum);
        ttf_free_bitmap(&b);
    }
    return 0;
}
