#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Allocate, grow and free many blocks, then print a checksum of their contents. */
int main(void) {
    enum { N = 500 };
    unsigned char *blk[N];
    size_t sz[N];
    unsigned long long sum = 0;
    unsigned seed = 12345;
    for (int i = 0; i < N; i++) {
        seed = seed * 1103515245u + 12345u;
        sz[i] = 1 + (seed >> 16) % 3000;
        blk[i] = malloc(sz[i]);
        if (!blk[i]) { puts("RESULT heap FAIL malloc"); return 1; }
        memset(blk[i], i & 0xFF, sz[i]);
    }
    for (int i = 0; i < N; i += 2) { free(blk[i]); blk[i] = NULL; }
    for (int i = 1; i < N; i += 2) {
        size_t n = sz[i] * 2 + 7;
        unsigned char *p = realloc(blk[i], n);
        if (!p) { puts("RESULT heap FAIL realloc"); return 1; }
        for (size_t k = 0; k < sz[i]; k++) if (p[k] != (i & 0xFF)) { puts("RESULT heap FAIL data"); return 1; }
        memset(p + sz[i], 0xA5, n - sz[i]);
        blk[i] = p; sz[i] = n;
    }
    int *z = calloc(1000, sizeof(int));
    for (int i = 0; i < 1000; i++) if (z[i]) { puts("RESULT heap FAIL calloc"); return 1; }
    free(z);
    for (int i = 1; i < N; i += 2) {
        for (size_t k = 0; k < sz[i]; k++) sum = (sum * 31 + blk[i][k]) % 1000000007ull;
        free(blk[i]);
    }
    /* One big block (1 MB) */
    char *big = malloc(1 << 20);
    if (!big) { puts("RESULT heap FAIL big"); return 1; }
    memset(big, 1, 1 << 20);
    free(big);
    printf("RESULT heap OK checksum=%llu\n", sum);
    return 0;
}
