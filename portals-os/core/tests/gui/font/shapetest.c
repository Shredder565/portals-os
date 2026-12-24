/* shapetest.c - host driver for win32/gui/font/bidi.c and shape.c (built by
 * shapetest.py):
 *   shapetest bidi BidiTest.txt BidiCharacterTest.txt
 *   shapetest shape FONT           lines "SCRIPT(a|h|l) RTL FULL hex hex ..." from
 *                                  stdin -> "gid=cluster@x,y+adv|..." (as hb-shape prints)
 *   shapetest fuzz FONT ROUNDS     shape with damaged copies of the font's layout tables */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#define TTF_ALLOC(n) malloc(n)
#define TTF_FREE(p) free(p)
#define BIDI_ALLOC(n) malloc(n)
#define BIDI_FREE(p) free(p)
#include "ttf.c"
#include "bidi.c"
#include "shape.c"

static char line[1 << 16];
static int bidi(const char *a, const char *b)
{
    static const char *const nm[] = { "L", "R", "AL", "EN", "ES", "ET", "AN", "CS", "NSM", "BN", "B", "S", "WS", "ON", "LRE", "LRO", "RLE", "RLO", "PDF", "LRI", "RLI", "FSI", "PDI" };
    long n = 0, bad = 0, total_bad = 0;
    int lev[512], ord[512], nl = 0, no = 0;
    FILE *f = fopen(a, "r");
    if (!f) return 2;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        if (!strncmp(line, "@Levels:", 8)) { nl = 0; for (char *p = strtok(line + 8, " \t\n"); p; p = strtok(NULL, " \t\n")) lev[nl++] = *p == 'x' ? -1 : atoi(p); continue; }
        if (!strncmp(line, "@Reorder:", 9)) { no = 0; for (char *p = strtok(line + 9, " \t\n"); p; p = strtok(NULL, " \t\n")) ord[no++] = atoi(p); continue; }
        if (line[0] == '@') continue;
        char *s = strchr(line, ';');
        *s = 0;
        const int bits = (int)strtol(s + 1, NULL, 16);
        unsigned char cl[512], lv[512], l2[512];
        int k = 0, map[512], o[512];
        for (char *p = strtok(line, " \t\n"); p; p = strtok(NULL, " \t\n")) { int i = 0; while (strcmp(nm[i], p)) i++; cl[k++] = (unsigned char)i; }
        for (int q = 0; q < 3; q++) {
            if (!(bits >> q & 1)) continue;
            bidi_levels(NULL, cl, k, q == 0 ? 2 : q == 1 ? 0 : 1, lv);
            int ok = 1, m = 0;
            for (int i = 0; i < k; i++) if (lev[i] >= 0) { ok &= lev[i] == lv[i]; map[m] = i; l2[m++] = lv[i]; }
            bidi_reorder(l2, m, o);
            for (int i = 0; i < m && m == no; i++) ok &= map[o[i]] == ord[i];
            n++; bad += !(ok && m == no);
        }
    }
    fclose(f);
    printf("BidiTest: %ld cases, %ld wrong\n", n, bad);
    total_bad = bad; n = bad = 0;
    if (!(f = fopen(b, "r"))) return 2;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char *q[5] = { line };
        for (int i = 1; i < 5; i++) { q[i] = strchr(q[i - 1], ';'); *q[i]++ = 0; }
        unsigned int cps[512];
        unsigned char lv[512], l2[512];
        int k = 0, want[512], i = 0, o[512], w = 0, m = 0, map[512], oo[512];
        for (char *p = strtok(q[0], " "); p; p = strtok(NULL, " ")) cps[k++] = (unsigned int)strtoul(p, NULL, 16);
        for (char *p = strtok(q[3], " "); p; p = strtok(NULL, " ")) want[i++] = *p == 'x' ? -1 : atoi(p);
        for (char *p = strtok(q[4], " \n"); p; p = strtok(NULL, " \n")) o[w++] = atoi(p);
        int ok = bidi_levels(cps, NULL, k, atoi(q[1]), lv) == atoi(q[2]);
        for (i = 0; i < k; i++) if (want[i] >= 0) { ok &= want[i] == lv[i]; map[m] = i; l2[m++] = lv[i]; }
        bidi_reorder(l2, m, oo);
        for (i = 0; i < m && m == w; i++) ok &= map[oo[i]] == o[i];
        n++; bad += !(ok && m == w);
    }
    fclose(f);
    printf("BidiCharacterTest: %ld cases, %ld wrong\n", n, bad);
    return total_bad || bad;
}
static unsigned char *load(const char *p, unsigned int *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) exit(2);
    fseek(f, 0, SEEK_END); *n = (unsigned int)ftell(f); rewind(f);
    unsigned char *d = malloc(*n);
    if (fread(d, 1, *n, f) != *n) exit(2);
    fclose(f);
    return d;
}
int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "bidi")) return bidi(argv[2], argv[3]);
    if (argc < 3) return 2;
    unsigned int n;
    unsigned char *d = load(argv[2], &n);
    ttf_face f;
    if (ttf_load(&f, d, n, 0)) { printf("not a font\n"); return 2; }
    static shape_glyph g[8192];
    if (!strcmp(argv[1], "fuzz")) {
        static const unsigned int txt[3][16] = { { 0x644, 0x627, 0x627, 0x644, 0x644, 0x651, 0x64E, 0x647, 0x20, 0x628, 0x650, 0x633, 0x652, 0x645, 0x200D, 0x647 },
            { 0x5E9, 0x5C1, 0x5B8, 0x5DC, 0x5D5, 0x5B9, 0x5DD, 0x5D1, 0x5BC, 0x5B0, 0x20, 0x5E8, 0x5B5, 0x5D0, 0x5E9, 0x5C2 },
            { 'e', 0x301, 'x', 0x323, 0x307, 'f', 'f', 'i', 'A', 'V', 0x30A, 0x41E, 0x301, 0x3B1, 0x313, 0x301 } };
        const unsigned int tabs[3] = { f.gsub, f.gpos, f.gdef };
        unsigned int r = 12345, glyphs = 0;
        for (int it = 0; it < atoi(argv[3]); it++) {
            unsigned char *c = malloc(n);
            memcpy(c, d, n);
#define RND(k) (r ^= r << 13, r ^= r >> 17, r ^= r << 5, r % (k))
            for (int k = 1 + (int)RND(30); k; k--) {
                const unsigned int t = tabs[RND(3)], span = RND(3) ? 4000 : 40;
                if (!t) continue;
                const unsigned int at = t + RND(span);
                if (at + 1 >= n) continue;
                if (RND(2)) c[at] = (unsigned char)RND(256); else { c[at] = RND(2) ? 0xFF : 0; c[at + 1] = (unsigned char)RND(256); }
            }
            ttf_face q;
            if (!ttf_load(&q, c, n, 0))
                for (int t = 0; t < 3; t++) { int k = shape_run(&q, txt[t], 16, t == 0 ? SHAPE_ARABIC : t == 1 ? SHAPE_HEBREW : SHAPE_LATIN, (t < 2 ? SHAPE_RTL : 0) | SHAPE_ALL, g, 256); if (k > 0) glyphs += (unsigned int)k; }
            free(c);
        }
        printf("fuzz: %s rounds, %u glyphs\n", argv[3], glyphs);
        free(d);
        return 0;
    }
    while (fgets(line, sizeof line, stdin)) {
        unsigned int cps[4096];
        int k = 0;
        char *p = strtok(line, " \n"), sc = p ? *p : 'l';
        const int rtl = atoi(strtok(NULL, " \n")), full = atoi(strtok(NULL, " \n"));
        while ((p = strtok(NULL, " \n")) && k < 4096) cps[k++] = (unsigned int)strtoul(p, NULL, 16);
        const int m = shape_run(&f, cps, k, sc == 'a' ? SHAPE_ARABIC : sc == 'h' ? SHAPE_HEBREW : SHAPE_LATIN, (rtl ? SHAPE_RTL : 0) | (full ? SHAPE_ALL : 0), g, 8192);
        for (int i = 0; i < m; i++) { printf("%s%u=%d", i ? "|" : "", g[i].gid, g[i].cluster); if (g[i].x || g[i].y) printf("@%d,%d", g[i].x, g[i].y); printf("+%d", g[i].adv); }
        printf("\n");
    }
    free(d);
    return 0;
}
