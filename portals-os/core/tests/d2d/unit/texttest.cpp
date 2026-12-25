/* texttest.cpp - the line breaking of win32/dwrite/linebreak.h against Unicode's LineBreakTest.txt (argument 1). */
#include "../../../win32/dwrite/linebreak.h"
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    FILE *f = argc > 1 ? fopen(argv[1], "r") : NULL;
    if (!f) { puts("SKIP d2d line breaking: no LineBreakTest.txt (package unicode-data)"); return 0; }
    static char l[65536]; int n = 0, bad = 0, no = 0, tailored = 0;
    while (fgets(l, sizeof l, f)) {
        no++;
        uint32_t cp[256]; uint8_t want[257], got[257]; int k = 0;
        char *h = strchr(l, '#'); if (h) *h = 0;
        for (char *t = strtok(l, " \t\n"); t; t = strtok(NULL, " \t\n")) {
            if (!strcmp(t, "\xc3\xb7")) want[k] = 1; else if (!strcmp(t, "\xc3\x97")) want[k] = 0; else if (k < 256) cp[k++] = (uint32_t)strtoul(t, NULL, 16);
        }
        if (!k) continue;
        n++; got[0] = 0;
        if (!line_breaks(cp, k, got)) return 1;
        /* the file expects a break in ",0" (its tailored rule for numbers); rule LB25 as printed keeps "IS x NU" together, and so do we */
        for (int i = 1; i < k; i++) { int p = i - 1; while (p && uc_lbclass(cp[p]) == LB_CM) p--; if (want[i] && uc_lbclass(cp[p]) == LB_IS && uc_lbclass(cp[i]) == LB_NU) { want[i] = 0; tailored++; } }
        for (int i = 1; i <= k; i++) if ((got[i] != 0) != want[i]) { if (bad++ < 12) { printf("   line %d, before character %d: %d, expected %d:", no, i, got[i], want[i]); for (int j = 0; j < k; j++) printf(" %04X", cp[j]); puts(""); } break; }
    }
    printf("%s d2d line breaking: %d of %d lines of LineBreakTest.txt (%d places judged by rule LB25 instead of the file's tailoring)\n", bad ? "FAIL" : "PASS", n - bad, n, tailored);
    return bad != 0;
}
