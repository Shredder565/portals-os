/* regiontest.c - win32/gui/kernel/region.c on the build machine: random region expressions against bitmaps.
 * cc -O1 -g -fsanitize=address,undefined -o regiontest regiontest.c && ./regiontest */
#define REGION_HOST_TEST 1
#include "../../win32/gui/kernel/region.c"
#include <stdio.h>
#define W 24
typedef struct { unsigned char p[W][W]; } bm;
static unsigned long long seed = 1;
static int rnd(int n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (int)((seed >> 33) % (unsigned)n); }
static int bad;
static void check(const rgn_t *a, const bm *m, const char *what)
{
    static bm q;
    memset(&q, 0, sizeof q);
    int e = 0;
    for (int i = 0; i < a->n; i++) {
        const rect_t *r = &a->r[i], *p = i ? r - 1 : NULL;
        if (r_empty(r)) e = 1;
        if (p && p->t == r->t && (p->b != r->b || p->r >= r->l)) e = 2;               /* touching or overlapping in a band */
        if (p && p->t != r->t && p->b > r->t) e = 3;
        for (int y = r->t; y < r->b; y++) for (int x = r->l; x < r->r; x++) q.p[y][x]++;
    }
    if (memcmp(&q, m, sizeof q)) e = 4;
    for (int i = 0; i < 20; i++) { int x = rnd(W), y = rnd(W); if (rgn_has(a, x, y) != m->p[y][x]) e = 5; }
    rect_t b = { rnd(W), rnd(W), rnd(W + 1), rnd(W + 1) };
    int hit = 0;
    for (int y = b.t; y < b.b; y++) for (int x = b.l; x < b.r; x++) hit |= m->p[y][x];
    if (rgn_meets(a, b) != hit) e = 6;
    if (e && !bad++) printf("FAIL %s: error %d\n", what, e);
}
int main(void)
{
    enum { N = 6 };
    rgn_t r[N];
    static bm m[N];
    memset(r, 0, sizeof r);
    int ops = 0;
    for (int k = 0; k < 200000 && !bad; k++, ops++) {
        int d = rnd(N), a = rnd(N), b = rnd(N), op = 1 + rnd(6);
        if (op == 6) {                                     /* a new one from rectangles */
            rect_t v[7];
            int n = rnd(8);
            memset(&m[d], 0, sizeof m[d]);
            for (int i = 0; i < n; i++) {
                v[i].l = rnd(W); v[i].t = rnd(W); v[i].r = rnd(W + 1); v[i].b = rnd(W + 1);
                for (int y = v[i].t; y < v[i].b; y++) for (int x = v[i].l; x < v[i].r; x++) m[d].p[y][x] = 1;
            }
            rgn_from_rects(&r[d], v, n);
            check(&r[d], &m[d], "from_rects");
            continue;
        }
        bm o;
        for (int i = 0; i < W * W; i++) { int p = m[a].p[i / W][i % W], q = m[b].p[i / W][i % W]; o.p[i / W][i % W] = (unsigned char)(op == 1 ? p & q : op == 2 ? p | q : op == 3 ? p ^ q : op == 4 ? p & !q : p); }
        rgn_op(&r[d], &r[a], &r[b], op);
        m[d] = o;
        check(&r[d], &m[d], op == 1 ? "and" : op == 2 ? "or" : op == 3 ? "xor" : op == 4 ? "diff" : "copy");
        int e = rnd(N);
        if (rgn_same(&r[d], &r[e]) != !memcmp(&m[d], &m[e], sizeof m[d])) { bad++; printf("FAIL same\n"); }
    }
    for (int i = 0; i < N; i++) rgn_free(&r[i]);
    printf("%s regiontest: %d operations\n", bad ? "FAIL" : "PASS", ops);
    return bad != 0;
}
