/* pngtest.c - win32/gui/user/png.c on the build machine, called by pngtest.py:
 *   pngtest FILE        prints "W H" and the pixels in hexadecimal, or "bad"
 *   pngtest -fuzz N FILES...   damaged copies (the CRCs are made right again, so that the damage gets past them) */
#define PNG_HOST_TEST 1
#include "../../win32/gui/user/png.c"
#include "../../net/http/inflate.c"
#include <stdio.h>
void tls_random(void *b, size_t n) { memset(b, 0, n); }
s64 tls_host_time_override;
static u8 *load(const char *f, u32 *n) { FILE *h = fopen(f, "rb"); if (!h) exit(2); fseek(h, 0, SEEK_END); *n = (u32)ftell(h); rewind(h); u8 *b = malloc(*n + 1); if (fread(b, 1, *n, h) != *n) exit(2); fclose(h); return b; }
static u64 seed = 7;
static u32 rnd(u32 n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (u32)(seed >> 33) % n; }
int main(int c, char **v)
{
    u32 n, *px; int w, h;
    if (c == 2) {
        u8 *b = load(v[1], &n);
        if (png_decode(b, n, 4096, &w, &h, &px)) { puts("bad"); free(b); return 0; }
        printf("%d %d", w, h);
        for (int i = 0; i < w * h; i++) printf(" %08x", px[i]);
        puts("");
        free(px); free(b);
        return 0;
    }
    int rounds = atoi(v[2]), good = 0;
    for (int r = 0; r < rounds; r++) {
        u8 *b = load(v[3 + r % (c - 3)], &n);
        for (int k = 1 + (int)rnd(6); k; k--) b[8 + rnd(n - 8)] = (u8)rnd(256);
        if (!rnd(4)) n = 1 + rnd(n);
        if (rnd(3)) for (u32 at = 8; at + 12 <= n; ) { u32 l = be(b + at); if (l > n - at - 12) break; u32 q = crc32_update(0, b + at + 4, l + 4); for (int i = 0; i < 4; i++) b[at + 8 + l + (u32)i] = (u8)(q >> (24 - 8 * i)); at += l + 12; }
        u8 *e = malloc(n);                                 /* exactly as long: the sanitizer sees a read past the end */
        memcpy(e, b, n);
        if (!png_decode(e, n, 1024, &w, &h, &px)) { good++; free(px); }
        free(e); free(b);
    }
    printf("fuzz: %d rounds, %d still decoded\n", rounds, good);
    return 0;
}
