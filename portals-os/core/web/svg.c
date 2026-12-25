/*
 * svg.c - draws the simple part of SVG: paths, rectangles, circles, lines and
 * polygons with one colour each, transforms, groups, <use>, viewBox. That is
 * what icons and most logos consist of. No text, filters, masks or style
 * sheets; a gradient becomes the mean of its colours.
 */
#include "wint.h"

typedef struct { float a, b, c, d, e, f; } Mat;
typedef struct { float x0, y0, x1, y1; int dir; } Edge;
typedef struct { u32 fill, stroke; u8 has_fill, has_stroke, evenodd; float op, fop, sop, sw; u32 color; } Paint;
typedef struct {
    Page *p; Mem *m; u32 *px; int stride; web_rect clip; int argb;
    Edge *e; int ne, ce; float *cov; int depth, shapes; double work;
    float cx, cy, sx, sy; int open;                            /* the current point, in user units */
    float *seg; int nseg, cseg;                                /* flattened: x, y, 1 = begins a new part */
    Node *svg;
} Svg;

static Mat mul(Mat m, Mat n) { Mat r = { m.a * n.a + m.c * n.b, m.b * n.a + m.d * n.b, m.a * n.c + m.c * n.d, m.b * n.c + m.d * n.d, m.a * n.e + m.c * n.f + m.e, m.b * n.e + m.d * n.f + m.f }; return r; }
static int fine(float v) { return v > -1e6f && v < 1e6f; }
static const char *at(Svg *s, Node *n, const char *name) { int k = name_find(&s->p->names, name, (int)strlen(name)); return k ? attr(n, k) : NULL; }
static int numbers(const char **ps, float *v, int max)
{
    const char *s = *ps, *e;
    int n = 0;
    while (n < max) {
        while (is_ws((u8)*s) || *s == ',') s++;
        if (!((*s >= '0' && *s <= '9') || *s == '-' || *s == '+' || *s == '.')) break;
        double d = parse_double(s, &e);
        if (e == s) break;
        v[n++] = d > 1e7 ? 1e7f : d < -1e7 ? -1e7f : (float)d;
        s = e;
    }
    *ps = s;
    return n;
}
static float num_at(Svg *s, Node *n, const char *name, float d) { const char *v = at(s, n, name); if (!v) return d; float x; if (numbers(&v, &x, 1) != 1) return d; return *v == '%' ? d : x; }
static Mat transform(const char *s)
{
    Mat m = { 1, 0, 0, 1, 0, 0 };
    for (int k = 0; s && *s && k < 30; k++) {
        while (is_ws((u8)*s) || *s == ',') s++;
        const char *name = s;
        while (*s && *s != '(') s++;
        if (!*s) break;
        s++;
        float v[6];
        int n = numbers(&s, v, 6);
        while (*s && *s != ')') s++;
        if (*s) s++;
        Mat t = { 1, 0, 0, 1, 0, 0 };
        if (ieqn(name, "translate", 9) && n) { t.e = v[0]; t.f = n > 1 ? v[1] : 0; }
        else if (ieqn(name, "scale", 5) && n) { t.a = v[0]; t.d = n > 1 ? v[1] : v[0]; }
        else if (ieqn(name, "matrix", 6) && n == 6) { t.a = v[0]; t.b = v[1]; t.c = v[2]; t.d = v[3]; t.e = v[4]; t.f = v[5]; }
        else if (ieqn(name, "rotate", 6) && n) { float r = v[0] * .017453293f, c = cosf(r), q = sinf(r); t.a = c; t.b = q; t.c = -q; t.d = c; if (n == 3) { Mat a = { 1, 0, 0, 1, v[1], v[2] }, b = { 1, 0, 0, 1, -v[1], -v[2] }; t = mul(mul(a, t), b); } }
        else if (ieqn(name, "skewX", 5) && n) t.c = tanf(v[0] * .017453293f);
        else if (ieqn(name, "skewY", 5) && n) t.b = tanf(v[0] * .017453293f);
        m = mul(m, t);
    }
    return m;
}

/* ---- filling: 4 lines per pixel row, exact coverage along x ---- */
static void edge(Svg *s, float x0, float y0, float x1, float y1)
{
    if (!fine(x0) || !fine(y0) || !fine(x1) || !fine(y1) || y0 == y1 || s->ne >= 200000) return;
    GROW(s->m, s->e, s->ne, s->ce);
    Edge *e = &s->e[s->ne++];
    if (y0 < y1) *e = (Edge){ x0, y0, x1, y1, 1 }; else *e = (Edge){ x1, y1, x0, y0, -1 };
}
static int by_y(const void *a, const void *b) { float x = ((const Edge *)a)->y0, y = ((const Edge *)b)->y0; return x < y ? -1 : x > y; }
static void blend(Svg *s, u32 *q, u32 c, float a)
{
    a *= (float)(c >> 24) / 255;
    int k = (int)(a * 256 + .5f);
    if (k <= 0) return;
    if (k > 256) k = 256;
    if (!s->argb) { u32 d = *q; *q = (((d & 0xFF00FF) * (u32)(256 - k) + (c & 0xFF00FF) * (u32)k) >> 8 & 0xFF00FF) | (((d >> 8 & 0xFF) * (u32)(256 - k) + (c >> 8 & 0xFF) * (u32)k) & 0xFF00); return; }
    float da = (float)(*q >> 24) / 255, oa = a + da * (1 - a);
    u32 r = 0;
    for (int i = 0; i < 24; i += 8) { float v = ((float)(c >> i & 255) * a + (float)(*q >> i & 255) * da * (1 - a)) / oa; r |= (u32)(v + .5f) << i; }
    *q = r | (u32)(oa * 255 + .5f) << 24;
}
typedef struct { float x; int d; } Cross;
static void fill(Svg *s, u32 c, float op, int evenodd)
{
    float lo = 1e9f, hi = -1e9f;
    int w = s->clip.x1 - s->clip.x0, first = 0;
    if (s->ne && w > 0 && op > 0 && s->work > 0) {
        qsort(s->e, (size_t)s->ne, sizeof *s->e, by_y);
        for (int i = 0; i < s->ne; i++) { lo = fmin2(lo, s->e[i].y0); hi = fmax2(hi, s->e[i].y1); }
        int y0 = imax((int)floorf(fmax2(lo, -1e6f)), s->clip.y0), y1 = imin((int)ceilf(fmin2(hi, 1e6f)), s->clip.y1);
        int *act = wan(s->m, (size_t)s->ne, sizeof(int)), na = 0;
        Cross *cr = wan(s->m, (size_t)s->ne + 1, sizeof *cr);
        for (int y = y0; y < y1 && s->work > 0; y++) {
            while (first < s->ne && s->e[first].y0 < (float)(y + 1)) act[na++] = first++;
            int k = 0, x0 = w, x1 = 0;
            for (int i = 0; i < na; i++) if (s->e[act[i]].y1 > (float)y) act[k++] = act[i];
            na = k;
            s->work -= na * 4 + 20;
            if (!na) continue;
            memset(s->cov, 0, (size_t)(w + 2) * sizeof(float));
            for (int q = 0; q < 4; q++) {
                float sy = (float)y + ((float)q + .5f) / 4;
                int n = 0, wind = 0;
                for (int i = 0; i < na; i++) { Edge *e = &s->e[act[i]]; if (sy < e->y0 || sy >= e->y1) continue; float x = e->x0 + (e->x1 - e->x0) * (sy - e->y0) / (e->y1 - e->y0) - (float)s->clip.x0; int j = n++; while (j && cr[j - 1].x > x) { cr[j] = cr[j - 1]; j--; } cr[j].x = x; cr[j].d = e->dir; if (n > 2000) break; }
                s->work -= n;
                for (int i = 0; i + 1 < n; i++) {
                    wind += evenodd ? 1 : cr[i].d;
                    if (evenodd ? !(wind & 1) : !wind) continue;
                    float a = fmax2(cr[i].x, 0), b = fmin2(cr[i + 1].x, (float)w);
                    if (b <= a) continue;
                    int ia = (int)a, ib = (int)b;
                    x0 = imin(x0, ia); x1 = imax(x1, imin(ib + 1, w));
                    if (ia == ib) s->cov[ia] += b - a;
                    else { s->cov[ia] += (float)(ia + 1) - a; for (int x = ia + 1; x < ib; x++) s->cov[x] += 1; s->cov[ib] += b - (float)ib; s->work -= (ib - ia) / 8; }
                }
            }
            u32 *row = s->px + (ptrdiff_t)y * s->stride + s->clip.x0;
            for (int x = x0; x < x1; x++) if (s->cov[x] > 0) blend(s, row + x, c, fmin2(s->cov[x] / 4, 1) * op);
        }
        wf(s->m, act); wf(s->m, cr);
    }
    s->ne = 0;
}

/* ---- building a shape: points in user units ---- */
static void put(Svg *s, float x, float y, int start) { if (s->nseg + 3 > 1200000) return; for (int i = 0; i < 3; i++) { GROW(s->m, s->seg, s->nseg, s->cseg); s->seg[s->nseg++] = i == 0 ? x : i == 1 ? y : (float)start; } }
static void move(Svg *s, float x, float y) { s->cx = s->sx = x; s->cy = s->sy = y; put(s, x, y, 1); }
static void line(Svg *s, float x, float y) { put(s, x, y, 0); s->cx = x; s->cy = y; }
static void cubic(Svg *s, float x1, float y1, float x2, float y2, float x, float y, float sc)
{
    float x0 = s->cx, y0 = s->cy, l = (fabsf(x1 - x0) + fabsf(y1 - y0) + fabsf(x2 - x1) + fabsf(y2 - y1) + fabsf(x - x2) + fabsf(y - y2)) * sc;
    int n = l < 1e6f ? (int)(sqrtf(l) * 1.2f) + 2 : 64;
    if (n > 64) n = 64;
    for (int i = 1; i <= n; i++) { float t = (float)i / (float)n, u = 1 - t, a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t; put(s, a * x0 + b * x1 + c * x2 + d * x, a * y0 + b * y1 + c * y2 + d * y, 0); }
    s->cx = x; s->cy = y;
}
static void arc(Svg *s, float rx, float ry, float rot, int large, int sweep, float x, float y, float sc)
{
    float x0 = s->cx, y0 = s->cy, ph = rot * .017453293f, c = cosf(ph), q = sinf(ph), dx = (x0 - x) / 2, dy = (y0 - y) / 2, xp = c * dx + q * dy, yp = -q * dx + c * dy;
    rx = fabsf(rx); ry = fabsf(ry);
    if (rx < 1e-6f || ry < 1e-6f || (dx == 0 && dy == 0)) { line(s, x, y); return; }
    float l = xp * xp / (rx * rx) + yp * yp / (ry * ry);
    if (l > 1) { l = sqrtf(l); rx *= l; ry *= l; }
    float nu = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp, de = rx * rx * yp * yp + ry * ry * xp * xp, k = de > 0 ? sqrtf(fmax2(nu / de, 0)) : 0;
    if (large == sweep) k = -k;
    float cxp = k * rx * yp / ry, cyp = -k * ry * xp / rx, cx = c * cxp - q * cyp + (x0 + x) / 2, cy = q * cxp + c * cyp + (y0 + y) / 2;
    float t0 = atan2f((yp - cyp) / ry, (xp - cxp) / rx), t1 = atan2f((-yp - cyp) / ry, (-xp - cxp) / rx), dt = t1 - t0;
    if (sweep && dt < 0) dt += 6.2831853f;
    if (!sweep && dt > 0) dt -= 6.2831853f;
    float len = fabsf(dt) * fmax2(rx, ry) * sc;
    int n = len < 1e6f ? (int)(sqrtf(len) * 1.5f) + 4 : 100;
    if (n > 100) n = 100;
    for (int i = 1; i < n; i++) { float t = t0 + dt * (float)i / (float)n, u = rx * cosf(t), v = ry * sinf(t); put(s, cx + c * u - q * v, cy + q * u + c * v, 0); }
    line(s, x, y);
}
static int flag(const char **ps, float *v) { const char *s = *ps; while (is_ws((u8)*s) || *s == ',') s++; if (*s != '0' && *s != '1') return 0; *v = (float)(*s - '0'); *ps = s + 1; return 1; }
static void path(Svg *s, const char *d, float sc)
{
    char cmd = 0, last = 0;
    float v[7], px = 0, py = 0;
    for (int k = 0; *d && k < 200000; k++) {
        while (is_ws((u8)*d) || *d == ',') d++;
        if ((*d | 32) >= 'a' && (*d | 32) <= 'z' && *d != 'e' && *d != 'E') cmd = *d++;
        else if (!*d || !cmd) break;
        else if (cmd == 'M') cmd = 'L';
        else if (cmd == 'm') cmd = 'l';
        int rel = cmd >= 'a', c = cmd | 32, n;
        float ox = rel ? s->cx : 0, oy = rel ? s->cy : 0, x, y;
        if (c == 'z') { line(s, s->sx, s->sy); last = 'z'; cmd = 0; while (is_ws((u8)*d) || *d == ',') d++; if ((*d | 32) >= 'a' && (*d | 32) <= 'z') { if ((*d | 32) != 'm') put(s, s->cx, s->cy, 1); continue; } break; }
        if (c == 'a') { if (numbers(&d, v, 3) != 3 || !flag(&d, v + 3) || !flag(&d, v + 4) || numbers(&d, v + 5, 2) != 2) break; arc(s, v[0], v[1], v[2], v[3] != 0, v[4] != 0, v[5] + ox, v[6] + oy, sc); last = 'a'; continue; }
        n = c == 'm' || c == 'l' || c == 't' ? 2 : c == 'h' || c == 'v' ? 1 : c == 'c' ? 6 : c == 's' || c == 'q' ? 4 : 0;
        if (!n || numbers(&d, v, n) != n) break;
        switch (c) {
        case 'm': move(s, v[0] + ox, v[1] + oy); break;
        case 'l': line(s, v[0] + ox, v[1] + oy); break;
        case 'h': line(s, v[0] + ox, s->cy); break;
        case 'v': line(s, s->cx, v[0] + oy); break;
        case 'c': px = v[2] + ox; py = v[3] + oy; cubic(s, v[0] + ox, v[1] + oy, px, py, v[4] + ox, v[5] + oy, sc); break;
        case 's': x = last == 'c' || last == 's' ? 2 * s->cx - px : s->cx; y = last == 'c' || last == 's' ? 2 * s->cy - py : s->cy; px = v[0] + ox; py = v[1] + oy; cubic(s, x, y, px, py, v[2] + ox, v[3] + oy, sc); break;
        case 'q': case 't':
            if (c == 'q') { px = v[0] + ox; py = v[1] + oy; x = v[2] + ox; y = v[3] + oy; }
            else { px = last == 'q' || last == 't' ? 2 * s->cx - px : s->cx; py = last == 'q' || last == 't' ? 2 * s->cy - py : s->cy; x = v[0] + ox; y = v[1] + oy; }
            cubic(s, s->cx + (px - s->cx) * 2 / 3, s->cy + (py - s->cy) * 2 / 3, x + (px - x) * 2 / 3, y + (py - y) * 2 / 3, x, y, sc);
            break;
        }
        last = (char)c;
    }
}
static void ellipse(Svg *s, float cx, float cy, float rx, float ry, float sc) { if (rx <= 0 || ry <= 0) return; move(s, cx + rx, cy); arc(s, rx, ry, 0, 0, 1, cx - rx, cy, sc); arc(s, rx, ry, 0, 0, 1, cx + rx, cy, sc); }

static void quad(Svg *s, const float *q)
{
    float ar = 0;
    for (int i = 0; i < 4; i++) { int j = (i + 1) & 3; ar += q[2 * i] * q[2 * j + 1] - q[2 * j] * q[2 * i + 1]; }
    for (int i = 0; i < 4; i++) { int j = (i + 1) & 3; if (ar >= 0) edge(s, q[2 * i], q[2 * i + 1], q[2 * j], q[2 * j + 1]); else edge(s, q[2 * j], q[2 * j + 1], q[2 * i], q[2 * i + 1]); }
}
static void draw(Svg *s, Mat m, Paint *pt, float sc)
{
    int n = s->nseg / 3;
    float *q = s->seg;
    s->shapes++;
    if (pt->has_fill && n > 1) {
        float x0 = 0, y0 = 0, px = 0, py = 0;
        for (int i = 0; i <= n; i++) {
            if (i == n || q[3 * i + 2] != 0) { if (i) edge(s, px, py, x0, y0); if (i == n) break; }
            float x = m.a * q[3 * i] + m.c * q[3 * i + 1] + m.e, y = m.b * q[3 * i] + m.d * q[3 * i + 1] + m.f;
            if (q[3 * i + 2] != 0) { x0 = x; y0 = y; } else edge(s, px, py, x, y);
            px = x; py = y;
        }
        fill(s, pt->fill, pt->op * pt->fop, pt->evenodd);
    }
    if (pt->has_stroke && pt->sw > 0) {
        float hw = fmax2(pt->sw * sc / 2, .5f), px = 0, py = 0;
        for (int i = 0; i < n; i++) {
            float x = m.a * q[3 * i] + m.c * q[3 * i + 1] + m.e, y = m.b * q[3 * i] + m.d * q[3 * i + 1] + m.f;
            if (q[3 * i + 2] == 0) {
                float dx = x - px, dy = y - py, l = sqrtf(dx * dx + dy * dy);
                if (l > 1e-4f) {
                    dx *= hw / l; dy *= hw / l;
                    float r[8] = { px - dy, py + dx, x - dy, y + dx, x + dy, y - dx, px + dy, py - dx };
                    quad(s, r);
                    if (hw > .8f && i + 1 < n && q[3 * i + 5] == 0) for (int k = 0; k < 8; k++) { float a = (float)k * .7853982f, b = a + .7853982f; edge(s, x + hw * cosf(a), y + hw * sinf(a), x + hw * cosf(b), y + hw * sinf(b)); }     /* round joins */
                }
            }
            px = x; py = y;
        }
        fill(s, pt->stroke, pt->op * pt->sop, 0);
    }
    s->nseg = 0;
}

/* ---- elements ---- */
static int paint_of(Svg *s, const char *v, u32 cur, u32 *out)          /* 0 none, 1 a colour, -1 unchanged */
{
    while (is_ws((u8)*v)) v++;
    if (ieqn(v, "none", 4) || ieqn(v, "transparent", 11)) return 0;
    if (ieqn(v, "currentcolor", 12)) { *out = cur; return 1; }
    if (ieqn(v, "url(", 4)) {
        const char *h = strchr(v, '#');
        int n = h ? (int)strcspn(h + 1, ")\"' ") : 0, cnt = 0;
        float r = 0, g = 0, b = 0;
        int stop = name_find(&s->p->names, "stop", 4);
        Node *grad = NULL;
        int id = h ? name_find(&s->p->names, h + 1, n) : 0;
        for (Node *q = s->svg; q && id; q = node_walk(q, s->svg)) if (q->idn == id) { grad = q; break; }
        for (Node *q = grad; q; q = node_walk(q, grad)) if (q->name == stop) {
            const char *c = at(s, q, "stop-color"), *st = attr(q, N_style);
            u32 k;
            char t[60] = "";
            if (st && (st = istrstr(st, "stop-color:"))) { snprintf(t, sizeof t, "%.*s", imin((int)strcspn(st + 11, ";"), 59), st + 11); c = t; while (*c == ' ') c++; }
            if (c && css_color(c, &k)) { r += (float)(k >> 16 & 255); g += (float)(k >> 8 & 255); b += (float)(k & 255); cnt++; }
        }
        if (!cnt) { *out = 0xFF808080; return 1; }
        *out = 0xFF000000 | (u32)(r / (float)cnt) << 16 | (u32)(g / (float)cnt) << 8 | (u32)(b / (float)cnt);
        return 1;
    }
    return css_color(v, out) ? 1 : -1;
}
static void prop(Svg *s, Paint *pt, const char *k, int kn, const char *v)
{
    float x;
    const char *q = v;
    int r;
    u32 c;
#define IS(t) (kn == (int)sizeof t - 1 && ieqn(k, t, kn))
    if (IS("fill")) { if ((r = paint_of(s, v, pt->color, &c)) >= 0) { pt->has_fill = (u8)r; if (r) pt->fill = c; } }
    else if (IS("stroke")) { if ((r = paint_of(s, v, pt->color, &c)) >= 0) { pt->has_stroke = (u8)r; if (r) pt->stroke = c; } }
    else if (IS("stroke-width")) { if (numbers(&q, &x, 1)) pt->sw = x; }
    else if (IS("opacity")) { if (numbers(&q, &x, 1)) pt->op *= fmax2(0, fmin2(1, *q == '%' ? x / 100 : x)); }
    else if (IS("fill-opacity")) { if (numbers(&q, &x, 1)) pt->fop = fmax2(0, fmin2(1, x)); }
    else if (IS("stroke-opacity")) { if (numbers(&q, &x, 1)) pt->sop = fmax2(0, fmin2(1, x)); }
    else if (IS("fill-rule")) pt->evenodd = istarts(v, "evenodd");
    else if (IS("color")) { if (css_color(v, &c)) pt->color = c; }
#undef IS
}
static Mat viewbox(Svg *s, Node *n, Mat m, float w, float h)
{
    const char *v = at(s, n, "viewbox"), *pa = at(s, n, "preserveaspectratio");
    float b[4];
    if (!v || numbers(&v, b, 4) != 4 || b[2] <= 0 || b[3] <= 0) return m;
    float kx = w / b[2], ky = h / b[3], ox = 0, oy = 0;
    if (!pa || !istrstr(pa, "none")) { float k = pa && istrstr(pa, "slice") ? fmax2(kx, ky) : fmin2(kx, ky); ox = (w - b[2] * k) / 2; oy = (h - b[3] * k) / 2; kx = ky = k; }
    Mat t = { kx, 0, 0, ky, ox - b[0] * kx, oy - b[1] * ky };
    return mul(m, t);
}
static void node(Svg *s, Node *n, Mat m, Paint pt)
{
    if (n->type != ND_ELEM || s->depth > 60 || s->shapes > 20000 || s->work <= 0 || !stack_ok(s->m)) return;
    const char *nm = name_str(&s->p->names, n->name);
    static const char *const skip[] = { "defs", "symbol", "clippath", "mask", "pattern", "lineargradient", "radialgradient", "marker", "title", "desc", "metadata", "style", "script", "foreignobject", "filter", "text" };
    for (int i = 0; i < COUNT(skip); i++) if (!strcmp(nm, skip[i]) && !(i == 1 && s->open)) return;
    s->open = 0;
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i < n->nattrs; i++) { const char *k = name_str(&s->p->names, n->attrs[i].name); if (!pass && !strcmp(k, "color")) prop(s, &pt, k, 5, n->attrs[i].val); if (pass) prop(s, &pt, k, (int)strlen(k), n->attrs[i].val); }
    const char *st = attr(n, N_style);
    for (int k = 0; st && *st && k < 100; k++) {
        while (is_ws((u8)*st) || *st == ';') st++;
        const char *c = st;
        while (*st && *st != ':' && *st != ';') st++;
        if (*st != ':') continue;
        int kn = (int)(st - c);
        const char *v = ++st;
        while (*st && *st != ';') st++;
        char t[120];
        while (is_ws((u8)*v)) v++;
        snprintf(t, sizeof t, "%.*s", (int)imin((int)(st - v), 119), v);
        if (kn == 7 && ieqn(c, "display", 7) && istarts(t, "none")) return;
        prop(s, &pt, c, kn, t);
    }
    const char *q = at(s, n, "display");
    if (q && ieq(q, "none")) return;
    if ((q = at(s, n, "transform"))) m = mul(m, transform(q));
    float sc = sqrtf(fabsf(m.a * m.d - m.b * m.c)), v[2];
    if (!(sc < 1e6f)) return;
    s->nseg = 0; s->cx = s->cy = s->sx = s->sy = 0;
    if (!strcmp(nm, "path")) { if ((q = at(s, n, "d"))) path(s, q, sc); draw(s, m, &pt, sc); }
    else if (!strcmp(nm, "rect")) {
        float x = num_at(s, n, "x", 0), y = num_at(s, n, "y", 0), w = num_at(s, n, "width", 0), h = num_at(s, n, "height", 0), rx = num_at(s, n, "rx", -1), ry = num_at(s, n, "ry", rx);
        if ((q = at(s, n, "width")) && strchr(q, '%')) w = 1e4f;
        if ((q = at(s, n, "height")) && strchr(q, '%')) h = 1e4f;
        if (rx < 0) rx = fmax2(ry, 0);
        if (ry < 0) ry = rx;
        rx = fmin2(rx, w / 2); ry = fmin2(ry, h / 2);
        if (w <= 0 || h <= 0) return;
        move(s, x + rx, y); line(s, x + w - rx, y); if (rx > 0) arc(s, rx, ry, 0, 0, 1, x + w, y + ry, sc); line(s, x + w, y + h - ry); if (rx > 0) arc(s, rx, ry, 0, 0, 1, x + w - rx, y + h, sc);
        line(s, x + rx, y + h); if (rx > 0) arc(s, rx, ry, 0, 0, 1, x, y + h - ry, sc); line(s, x, y + ry); if (rx > 0) arc(s, rx, ry, 0, 0, 1, x + rx, y, sc); line(s, x + rx, y);
        draw(s, m, &pt, sc);
    } else if (!strcmp(nm, "circle")) { float r = num_at(s, n, "r", 0); ellipse(s, num_at(s, n, "cx", 0), num_at(s, n, "cy", 0), r, r, sc); draw(s, m, &pt, sc); }
    else if (!strcmp(nm, "ellipse")) { ellipse(s, num_at(s, n, "cx", 0), num_at(s, n, "cy", 0), num_at(s, n, "rx", 0), num_at(s, n, "ry", 0), sc); draw(s, m, &pt, sc); }
    else if (!strcmp(nm, "line")) { move(s, num_at(s, n, "x1", 0), num_at(s, n, "y1", 0)); line(s, num_at(s, n, "x2", 0), num_at(s, n, "y2", 0)); pt.has_fill = 0; draw(s, m, &pt, sc); }
    else if (!strcmp(nm, "polygon") || !strcmp(nm, "polyline")) {
        int first = 1;
        if ((q = at(s, n, "points"))) while (numbers(&q, v, 2) == 2) { if (first) move(s, v[0], v[1]); else line(s, v[0], v[1]); first = 0; }
        if (!first && nm[4] == 'g') line(s, s->sx, s->sy);
        draw(s, m, &pt, sc);
    } else if (!strcmp(nm, "use")) {
        const char *h = attr(n, N_href);
        if (!h) h = at(s, n, "xlink:href");
        int id = h && *h == '#' ? name_find(&s->p->names, h + 1, (int)strlen(h + 1)) : 0;
        Node *t = NULL;
        for (Node *r = s->svg; r && id && !t; r = node_walk(r, s->svg)) if (r->idn == id) t = r;
        if (id && !t) t = by_id(s->p, id);
        if (!t || node_in(n, t)) return;
        Mat mv = { 1, 0, 0, 1, num_at(s, n, "x", 0), num_at(s, n, "y", 0) };
        m = mul(m, mv);
        if (!strcmp(name_str(&s->p->names, t->name), "symbol")) { m = viewbox(s, t, m, num_at(s, n, "width", num_at(s, s->svg, "width", 24)), num_at(s, n, "height", num_at(s, s->svg, "height", 24))); s->open = 1; }
        s->depth += 10;
        node(s, t, m, pt);
        s->depth -= 10; s->open = 0;
    } else {
        if (n->name == N_svg && n != s->svg) { Mat mv = { 1, 0, 0, 1, num_at(s, n, "x", 0), num_at(s, n, "y", 0) }; m = viewbox(s, n, mul(m, mv), num_at(s, n, "width", 100), num_at(s, n, "height", 100)); }
        s->depth++;
        for (Node *k = n->first; k; k = k->next) node(s, k, m, pt);
        s->depth--;
    }
}
static void run(Page *p, Node *svg, u32 *px, int stride, int argb, web_rect clip, float x, float y, float w, float h, u32 color)
{
    if (clip.x1 <= clip.x0 || clip.y1 <= clip.y0 || !(w > 0 && h > 0) || !fine(x) || !fine(y)) return;
    Svg s;
    memset(&s, 0, sizeof s);
    s.p = p; s.m = &p->mem; s.px = px; s.stride = stride; s.clip = clip; s.argb = argb; s.svg = svg; s.work = 3e7;
    s.cov = wan(&p->mem, (size_t)(clip.x1 - clip.x0) + 2, sizeof(float));
    Paint pt = { 0xFF000000, 0, 1, 0, 0, 1, 1, 1, 1, color | 0xFF000000 };
    Mat m = { 1, 0, 0, 1, x, y };
    m = viewbox(&s, svg, m, w, h);
    if (!name_find(&p->names, "viewbox", 7) || !at(&s, svg, "viewbox")) { m.a = m.d = argb ? 1 : (float)p->zoom; if (argb) { float iw = num_at(&s, svg, "width", w), ih = num_at(&s, svg, "height", h); if (iw > 0 && ih > 0) { m.a = w / iw; m.d = h / ih; } } }
    node(&s, svg, m, pt);
    wf(&p->mem, s.cov); wf(&p->mem, s.e); wf(&p->mem, s.seg);
}
void svg_paint(Page *p, web_canvas *cv, Node *svg, float x, float y, float w, float h, web_rect clip, u32 color)
{
    clip.x0 = imax(clip.x0, 0); clip.y0 = imax(clip.y0, 0); clip.x1 = imin(clip.x1, cv->w); clip.y1 = imin(clip.y1, cv->h);
    run(p, svg, cv->px, cv->stride, 0, clip, x, y, w, h, color);
}
/* a file that is a picture: parsed as a separate tree, drawn once at twice the size it asks for (it may be shown bigger) */
int svg_image(Page *p, const void *data, int len, Image *im)
{
    int n;
    char *t = html_decode(p, data, len, "text/html; charset=utf-8", &n);
    const char *b = istrstr(t, "<svg");
    if (!b) { wf(&p->mem, t); return 0; }
    Node *f = node_new(p, ND_FRAG, 0), *ctx = node_new(p, ND_ELEM, N_div), *svg = NULL;
    int at_ = p->npins;
    page_pin(p, f); page_pin(p, ctx);
    html_fragment(p, f, ctx, b, n - (int)(b - t));
    wf(&p->mem, t);
    for (Node *k = f->first; k && !svg; k = k->next) if (k->type == ND_ELEM && k->name == N_svg) svg = k;
    int ok = 0;
    if (svg) {
        Svg s = { .p = p };
        const char *v = at(&s, svg, "viewbox"), *wa_ = attr(svg, N_width), *ha = attr(svg, N_height);
        float vb[4] = { 0, 0, 0, 0 }, w = wa_ && !strchr(wa_, '%') ? num_at(&s, svg, "width", 0) : 0, h = ha && !strchr(ha, '%') ? num_at(&s, svg, "height", 0) : 0;
        if (v && numbers(&v, vb, 4) == 4 && vb[2] > 0 && vb[3] > 0) { if (w <= 0 && h <= 0) { w = vb[2]; h = vb[3]; } else if (w <= 0) w = h * vb[2] / vb[3]; else if (h <= 0) h = w * vb[3] / vb[2]; }
        if (w <= 0) w = 300;
        if (h <= 0) h = 150;
        if (w <= 4000 && h <= 4000 && w >= .5f && h >= .5f) {
            int k = w * h < 500 * 500 ? 2 : 1, W = imax((int)(w * (float)k + .5f), 1), H = imax((int)(h * (float)k + .5f), 1);
            im->w = imax((int)(w + .5f), 1); im->h = imax((int)(h + .5f), 1);
            im->pw = W; im->ph = H;
            im->px = wan(&p->mem, (size_t)W * (size_t)H, 4);
            im->alpha = 1;
            web_rect c = { 0, 0, W, H };
            run(p, svg, im->px, W, 1, c, 0, 0, (float)W, (float)H, 0);
            ok = 1;
        }
    }
    page_unpin(p, at_);
    node_free_tree(f); node_free_tree(ctx);
    return ok;
}
