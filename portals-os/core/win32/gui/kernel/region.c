/* region.c - see region.h. Tested on the build machine against bitmaps (tests/gui/regiontest.c). */
#ifndef REGION_HOST_TEST
#include "gui.h"
#endif
#include "region.h"

void rgn_free(rgn_t *a) { kg_free(a->r); a->r = NULL; a->n = a->cap = 0; }

static int put(rgn_t *a, int l, int t, int r, int b)
{
    if (a->n == a->cap) {
        const int c = a->cap ? a->cap * 2 : 8;
        rect_t *p = c <= RGN_MAX ? kg_alloc((size_t)c * sizeof *p) : NULL;
        if (!p) return -1;
        if (a->n) memcpy(p, a->r, (size_t)a->n * sizeof *p);
        kg_free(a->r);
        a->r = p; a->cap = c;
    }
    rect_t *q = &a->r[a->n++];
    q->l = l; q->t = t; q->r = r; q->b = b;
    return 0;
}

int rgn_rect(rgn_t *a, rect_t r)
{
    if (r_empty(&r)) { a->n = 0; return 0; }
    if (!a->cap && put(a, 0, 0, 0, 0)) return -1;
    a->r[0] = r; a->n = 1;
    return 0;
}

int rgn_copy(rgn_t *d, const rgn_t *s)
{
    if (d == s) return 0;
    if (d->cap < s->n) {
        rect_t *p = kg_alloc((size_t)s->n * sizeof *p);
        if (!p) return -1;
        kg_free(d->r);
        d->r = p; d->cap = s->n;
    }
    if (s->n) memcpy(d->r, s->r, (size_t)s->n * sizeof *d->r);
    d->n = s->n;
    return 0;
}

static int inside(int op, int a, int b) { return op == RGN_AND_ ? a & b : op == RGN_OR_ ? a | b : op == RGN_XOR_ ? a ^ b : a & !b; }

/* the end of the band that starts at i */
static int band(const rgn_t *a, int i) { int k = i; while (k < a->n && a->r[k].t == a->r[i].t) k++; return k; }

/* one band of the result: the spans of a[0..na) and b[0..nb), between t and bot; prev: where the last band of o starts */
static int merge(rgn_t *o, const rect_t *a, int na, const rect_t *b, int nb, int t, int bot, int op, int *prev)
{
    const int start = o->n;
    int ea = 0, eb = 0, in = 0, from = 0;                  /* edges: 2 * i is a left one, 2 * i + 1 a right one */
    while (ea < 2 * na || eb < 2 * nb) {
        const int xa = ea < 2 * na ? (ea & 1 ? a[ea / 2].r : a[ea / 2].l) : 0x7FFFFFFF;
        const int xb = eb < 2 * nb ? (eb & 1 ? b[eb / 2].r : b[eb / 2].l) : 0x7FFFFFFF;
        const int x = xa < xb ? xa : xb;
        if (ea < 2 * na && xa == x) ea++;
        if (eb < 2 * nb && xb == x) eb++;
        const int now = inside(op, ea & 1, eb & 1);
        if (now == in) continue;
        if (now) from = x;
        else if (x > from && put(o, from, t, x, bot)) return -1;
        in = now;
    }
    const int n = o->n - start;
    if (!n) return 0;
    if (*prev >= 0 && start - *prev == n && o->r[*prev].b == t) {       /* the same spans as the band above: one band */
        int i = 0;
        while (i < n && o->r[*prev + i].l == o->r[start + i].l && o->r[*prev + i].r == o->r[start + i].r) i++;
        if (i == n) { for (i = 0; i < n; i++) o->r[*prev + i].b = bot; o->n = start; return 0; }
    }
    *prev = start;
    return 0;
}

int rgn_op(rgn_t *d, const rgn_t *a, const rgn_t *b, int op)
{
    if (op == RGN_COPY_) return rgn_copy(d, a);
    if (op == RGN_AND_ && a->n == 1 && b->n == 1) {        /* the usual case */
        const rect_t *p = a->r, *q = b->r;
        rect_t r = { p->l > q->l ? p->l : q->l, p->t > q->t ? p->t : q->t, p->r < q->r ? p->r : q->r, p->b < q->b ? p->b : q->b };
        return rgn_rect(d, r);
    }
    rgn_t o = { 0, 0, NULL };
    int ia = 0, ib = 0, ea = band(a, 0), eb = band(b, 0), prev = -1, y = -0x7FFFFFFF - 1;
    while (ia < a->n || ib < b->n) {
        if (ia >= a->n && (op == RGN_AND_ || op == RGN_DIFF_)) break;
        if (ib >= b->n && op == RGN_AND_) break;
        const int ta = ia < a->n ? (a->r[ia].t > y ? a->r[ia].t : y) : 0x7FFFFFFF, tb = ib < b->n ? (b->r[ib].t > y ? b->r[ib].t : y) : 0x7FFFFFFF;
        const int t = ta < tb ? ta : tb, ina = ta == t && ia < a->n, inb = tb == t && ib < b->n;
        const int ba = ina ? a->r[ia].b : ta, bb = inb ? b->r[ib].b : tb, bot = ba < bb ? ba : bb;
        if (merge(&o, a->r + ia, ina ? ea - ia : 0, b->r + ib, inb ? eb - ib : 0, t, bot, op, &prev)) { rgn_free(&o); return -1; }
        y = bot;
        if (ina && a->r[ia].b == bot) { ia = ea; ea = band(a, ia); }
        if (inb && b->r[ib].b == bot) { ib = eb; eb = band(b, ib); }
    }
    kg_free(d->r);
    *d = o;
    return 0;
}

int rgn_op_rect(rgn_t *d, const rgn_t *a, rect_t b, int op)
{
    const rgn_t q = { r_empty(&b) ? 0 : 1, 0, &b };
    return rgn_op(d, a, &q, op);
}

static int from_rects(rgn_t *d, const rect_t *r, int n)
{
    if (n <= 1) { rect_t z = { 0, 0, 0, 0 }; return rgn_rect(d, n ? *r : z); }
    rgn_t a = { 0, 0, NULL }, b = { 0, 0, NULL };
    int e = from_rects(&a, r, n / 2) || from_rects(&b, r + n / 2, n - n / 2) || rgn_op(d, &a, &b, RGN_OR_);
    rgn_free(&a); rgn_free(&b);
    return e ? -1 : 0;
}
int rgn_from_rects(rgn_t *d, const rect_t *r, int n) { return n > RGN_MAX ? -1 : from_rects(d, r, n); }

void rgn_offset(rgn_t *a, int dx, int dy) { for (int i = 0; i < a->n; i++) { a->r[i].l += dx; a->r[i].r += dx; a->r[i].t += dy; a->r[i].b += dy; } }

rect_t rgn_box(const rgn_t *a)
{
    rect_t b = { 0, 0, 0, 0 };
    if (!a->n) return b;
    b = a->r[0];
    b.b = a->r[a->n - 1].b;
    for (int i = 1; i < a->n; i++) { if (a->r[i].l < b.l) b.l = a->r[i].l; if (a->r[i].r > b.r) b.r = a->r[i].r; }
    return b;
}
int rgn_type(const rgn_t *a) { return a->n == 0 ? 1 : a->n == 1 ? 2 : 3; }
int rgn_has(const rgn_t *a, int x, int y)
{
    for (int i = 0; i < a->n && a->r[i].t <= y; i++) if (y < a->r[i].b && x >= a->r[i].l && x < a->r[i].r) return 1;
    return 0;
}
int rgn_meets(const rgn_t *a, rect_t r)
{
    if (r_empty(&r)) return 0;
    for (int i = 0; i < a->n && a->r[i].t < r.b; i++) if (r.t < a->r[i].b && r.l < a->r[i].r && r.r > a->r[i].l) return 1;
    return 0;
}
int rgn_same(const rgn_t *a, const rgn_t *b) { return a->n == b->n && (!a->n || !memcmp(a->r, b->r, (size_t)a->n * sizeof *a->r)); }
