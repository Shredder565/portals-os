/*
 * paint.c - draws the boxes of layout.c into a 32-bit canvas in the order of
 * CSS 2 appendix E (backgrounds, floats, text, positioned boxes by z-index),
 * and finds what is under a point with the same walk, so that both agree.
 * Text is drawn by the host.
 */
#include "css.h"

typedef struct { float x0, y0, x1, y1; } R;
typedef struct { Page *p; web_canvas *cv; int ox, oy, vw, vh; Hit *hit; float hx, hy; int depth; } P;      /* ox, oy: where the viewport is in the canvas */
typedef struct { float x, y, w, h, r[4]; int round; } RR;
static R cut(R a, R b) { R r = { fmax2(a.x0, b.x0), fmax2(a.y0, b.y0), fmin2(a.x1, b.x1), fmin2(a.y1, b.y1) }; return r; }
static int none(R a) { return a.x0 >= a.x1 || a.y0 >= a.y1; }
static int fl(float v) { return v < -1e6f ? -1000000 : v > 1e6f ? 1000000 : (int)floorf(v + .5f); }

/* ---- pixels ------------------------------------------------------------------------------ */
static inline u32 blend(u32 d, u32 s, u32 a)
{
    if (a >= 255) return s & 0xFFFFFF;
    u32 rb = ((s & 0xFF00FF) * a + (d & 0xFF00FF) * (255 - a) + 0x800080), g = ((s & 0xFF00) * a + (d & 0xFF00) * (255 - a) + 0x8000);
    rb = (rb + (rb >> 8 & 0xFF00FF)) >> 8 & 0xFF00FF; g = (g + (g >> 8 & 0xFF00)) >> 8 & 0xFF00;
    return rb | g;
}
/* the part of a rectangle that is on the canvas and inside of the clip, in canvas pixels; 0: nothing */
static int area(P *q, R r, R clip, int *x0, int *y0, int *x1, int *y1)
{
    *x0 = imax(imax(fl(r.x0), fl(clip.x0)), 0) + q->ox; *y0 = imax(imax(fl(r.y0), fl(clip.y0)), 0) + q->oy;
    *x1 = imin(imin(fl(r.x1), fl(clip.x1)), q->vw) + q->ox; *y1 = imin(imin(fl(r.y1), fl(clip.y1)), q->vh) + q->oy;
    *x0 = imax(*x0, 0); *y0 = imax(*y0, 0); *x1 = imin(*x1, q->cv->w); *y1 = imin(*y1, q->cv->h);
    return *x0 < *x1 && *y0 < *y1;
}
static void fill(P *q, float x, float y, float w, float h, u32 c, R clip)
{
    int x0, y0, x1, y1;
    u32 a = c >> 24;
    R r = { x, y, x + w, y + h };
    if (!a || !area(q, r, clip, &x0, &y0, &x1, &y1)) return;
    for (int j = y0; j < y1; j++) { u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride; if (a == 255) for (int i = x0; i < x1; i++) d[i] = c & 0xFFFFFF; else for (int i = x0; i < x1; i++) d[i] = blend(d[i], c, a); }
}
/* how much of the pixel at px, py (its centre) a rounded rectangle covers, 0..1 */
static float cover(const RR *s, float px, float py)
{
    float dx = px - s->x, dy = py - s->y;
    int right = dx > s->w / 2, low = dy > s->h / 2;
    float r = s->r[low ? (right ? 2 : 3) : right ? 1 : 0];
    if (right) dx = s->w - dx;
    if (low) dy = s->h - dy;
    if (dx < r && dy < r) { float a = r - dx, b = r - dy, d = r - sqrtf(a * a + b * b) + .5f; return d < 0 ? 0 : d > 1 ? 1 : d; }
    float e = fmin2(dx, dy) + .5f;
    return e < 0 ? 0 : e > 1 ? 1 : e;
}
static void make_rr(const Style *s, float x, float y, float w, float h, RR *o)
{
    o->x = x; o->y = y; o->w = w; o->h = h; o->round = 0;
    float k = 1;
    for (int i = 0; i < 4; i++) { o->r[i] = fmax2(0, fmin2(len_px(&s->radius[i], w), 1e5f)); if (o->r[i] > .5f) o->round = 1; }
    if (!o->round) return;
    float t = o->r[0] + o->r[1], b = o->r[3] + o->r[2], l = o->r[0] + o->r[3], r = o->r[1] + o->r[2];
    if (t > w) k = fmin2(k, w / t);
    if (b > w) k = fmin2(k, w / b);
    if (l > h) k = fmin2(k, h / l);
    if (r > h) k = fmin2(k, h / r);
    for (int i = 0; i < 4; i++) o->r[i] *= k;
}
static void fill_rr(P *q, const RR *s, u32 c, R clip)
{
    if (!s->round) { fill(q, s->x, s->y, s->w, s->h, c, clip); return; }
    int x0, y0, x1, y1;
    R r = { s->x, s->y, s->x + s->w, s->y + s->h };
    if (!(c >> 24) || !area(q, r, clip, &x0, &y0, &x1, &y1)) return;
    float ma = fmax2(fmax2(s->r[0], s->r[1]), fmax2(s->r[2], s->r[3]));
    for (int j = y0; j < y1; j++) {
        u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride;
        float py = (float)(j - q->oy) + .5f;
        int mid = py > s->y + ma && py < s->y + s->h - ma;
        for (int i = x0; i < x1; i++) { float cv = mid ? 1 : cover(s, (float)(i - q->ox) + .5f, py); if (cv > 0) d[i] = blend(d[i], c, (u32)((float)(c >> 24) * cv + .5f)); }
    }
}
static void shadow(P *q, const Style *s, const RR *b, R clip)
{
    RR o = *b;
    int x0, y0, x1, y1;
    float bl = fmax2(s->shblur, 0);
    if (s->shadow_in) return;
    o.x += s->shx - s->shspread; o.y += s->shy - s->shspread; o.w += 2 * s->shspread; o.h += 2 * s->shspread;
    if (o.w <= 0 || o.h <= 0) return;
    for (int i = 0; i < 4; i++) o.r[i] = fmax2(0, o.r[i] + s->shspread) + bl / 2;
    R r = { o.x - bl, o.y - bl, o.x + o.w + bl, o.y + o.h + bl };
    if (!area(q, r, clip, &x0, &y0, &x1, &y1)) return;
    for (int j = y0; j < y1; j++) {
        u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride;
        for (int i = x0; i < x1; i++) {
            float px = (float)(i - q->ox) + .5f, py = (float)(j - q->oy) + .5f;
            if (cover(b, px, py) >= 1) continue;           /* not under the box itself */
            float dx = fabsf(px - o.x - o.w / 2) - o.w / 2, dy = fabsf(py - o.y - o.h / 2) - o.h / 2, rad = o.r[0], qx = dx + rad, qy = dy + rad;
            float dist = sqrtf(fmax2(qx, 0) * fmax2(qx, 0) + fmax2(qy, 0) * fmax2(qy, 0)) + fmin2(fmax2(qx, qy), 0) - rad;
            float a = bl > 0 ? .5f - dist / (2 * bl) : dist < 0 ? 1 : 0;
            if (a <= 0) continue;
            if (a > 1) a = 1;
            a = a * a * (3 - 2 * a);
            d[i] = blend(d[i], s->shc, (u32)((float)(s->shc >> 24) * a));
        }
    }
}
/* ---- pictures ---- */
static u32 *frame_of(Page *p, Image *im)
{
    if (im->nframes < 2) return im->px;
    double t = p->host.now(p->host.ctx), sum = 0;
    for (int i = 0; i < im->nframes; i++) sum += im->delay[i];
    if (!im->t0) im->t0 = t;
    double at = fmod(t - im->t0, sum);
    int k = 0;
    while (k < im->nframes - 1 && at >= im->delay[k]) at -= im->delay[k++];
    im->frame = k;
    int left = (int)(im->delay[k] - at) + 1;
    if (!p->anim || left < p->anim) p->anim = left;        /* paint again then */
    return im->frames[k];
}
static u32 sample(const u32 *s, int w, int h, float x, float y)       /* bilinear, premultiplied on the way */
{
    x -= .5f; y -= .5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - (float)x0, fy = y - (float)y0, a = 0, c[3] = { 0, 0, 0 };
    for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) {
        int xx = x0 + i < 0 ? 0 : x0 + i >= w ? w - 1 : x0 + i, yy = y0 + j < 0 ? 0 : y0 + j >= h ? h - 1 : y0 + j;
        u32 v = s[(size_t)yy * (size_t)w + (size_t)xx];
        float k = (i ? fx : 1 - fx) * (j ? fy : 1 - fy), al = (float)(v >> 24) * k;
        a += al; c[0] += (float)(v >> 16 & 255) * al; c[1] += (float)(v >> 8 & 255) * al; c[2] += (float)(v & 255) * al;
    }
    if (a < .5f) return 0;
    return (u32)(a + .5f) << 24 | (u32)(c[0] / a + .5f) << 16 | (u32)(c[1] / a + .5f) << 8 | (u32)(c[2] / a + .5f);
}
static u32 average(const u32 *s, int w, int h, float x0, float y0, float x1, float y1)
{
    int a = imax(0, (int)x0), b = imax(0, (int)y0), c = imin(w, imax((int)ceilf(x1), a + 1)), d = imin(h, imax((int)ceilf(y1), b + 1)), sx = imax(1, (c - a) / 6), sy = imax(1, (d - b) / 6);
    u32 al = 0, r = 0, g = 0, bl = 0, n = 0;
    for (int j = b; j < d; j += sy) for (int i = a; i < c; i += sx) { u32 v = s[(size_t)j * (size_t)w + (size_t)i], q = v >> 24; al += q; r += (v >> 16 & 255) * q; g += (v >> 8 & 255) * q; bl += (v & 255) * q; n++; }
    if (!al || !n) return 0;
    return al / n << 24 | r / al << 16 | g / al << 8 | bl / al;
}
/* the picture into the rectangle x, y, w, h; clipped by clip and by the rounded box (may be NULL) */
static void draw_image(P *q, Image *im, float x, float y, float w, float h, R clip, const RR *box)
{
    int x0, y0, x1, y1;
    R r = { x, y, x + w, y + h };
    u32 *s = im->state == 2 ? frame_of(q->p, im) : NULL;
    if (!s || w < .5f || h < .5f || !area(q, r, clip, &x0, &y0, &x1, &y1)) return;
    int iw = im->pw ? im->pw : im->w, ih = im->pw ? im->ph : im->h;
    float kx = (float)iw / w, ky = (float)ih / h;
    int same = fabsf(kx - 1) < 1e-4f && fabsf(ky - 1) < 1e-4f, down = kx > 1.2f || ky > 1.2f, bx = fl(x), by = fl(y);
    for (int j = y0; j < y1; j++) {
        u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride;
        for (int i = x0; i < x1; i++) {
            u32 v;
            int px = i - q->ox, py = j - q->oy;
            if (same) { int sx = px - bx, sy = py - by; if (sx < 0 || sy < 0 || sx >= iw || sy >= ih) continue; v = s[(size_t)sy * (size_t)iw + (size_t)sx]; }
            else if (down) v = average(s, iw, ih, ((float)px - x) * kx, ((float)py - y) * ky, ((float)px + 1 - x) * kx, ((float)py + 1 - y) * ky);
            else v = sample(s, iw, ih, ((float)px + .5f - x) * kx, ((float)py + .5f - y) * ky);
            u32 a = v >> 24;
            if (box) a = (u32)((float)a * cover(box, (float)px + .5f, (float)py + .5f) + .5f);
            if (a) d[i] = blend(d[i], v, a);
        }
    }
}
static u32 mix2(u32 a, u32 b, float t)
{
    float aa = (float)(a >> 24), ab = (float)(b >> 24), al = aa + (ab - aa) * t;
    if (al < .5f) return 0;
    u32 o = (u32)(al + .5f) << 24;
    for (int sh = 0; sh < 24; sh += 8) { float v = ((float)(a >> sh & 255) * aa * (1 - t) + (float)(b >> sh & 255) * ab * t) / al; o |= (u32)(v + .5f) << sh; }
    return o;
}
static void draw_gradient(P *q, const Grad *g, float x, float y, float w, float h, R clip, const RR *box)
{
    int x0, y0, x1, y1;
    R r = { x, y, x + w, y + h };
    if (w <= 0 || h <= 0 || g->n < 1 || !area(q, r, clip, &x0, &y0, &x1, &y1)) return;
    float at[130], len, dx = 0, dy = 1;
    int n = imin(g->n, 128);
    if (g->radial) len = g->circle ? sqrtf(w * w + h * h) / 2 : 1;
    else {
        float an = g->angle;
        if (!g->has_angle) { int m = g->to; an = m == 1 ? 0 : m == 2 ? 90 : m == 4 ? 180 : m == 8 ? 270 : atan2f(h, w) * 57.29578f; if (m == 3) an = 90 - an; else if (m == 6) an = 90 + an; else if (m == 12) an = 270 - an; else if (m == 9) an = 270 + an; }
        dx = sinf(an / 57.29578f); dy = -cosf(an / 57.29578f);
        len = fabsf(w * dx) + fabsf(h * dy);
    }
    if (len < .01f) len = .01f;
    float real = g->radial && !g->circle ? sqrtf(w * w + h * h) / 2 : len;
    for (int i = 0; i < n; i++) at[i] = g->s[i].kind == 1 ? g->s[i].at : g->s[i].kind == 2 ? g->s[i].at / real : i == 0 ? 0 : i == n - 1 ? 1 : -1;
    for (int i = 1; i < n; i++) if (at[i] < 0 && g->s[i].kind == 0) { int j = i; while (j < n && at[j] < 0) j++; float a = at[i - 1], b = j < n ? at[j] : 1; for (int k = i; k < j; k++) at[k] = a + (b - a) * (float)(k - i + 1) / (float)(j - i + 1); }
    for (int i = 1; i < n; i++) if (at[i] < at[i - 1]) at[i] = at[i - 1];
    for (int j = y0; j < y1; j++) {
        u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride;
        for (int i = x0; i < x1; i++) {
            float px = (float)(i - q->ox) + .5f, py = (float)(j - q->oy) + .5f, ux = px - x - w / 2, uy = py - y - h / 2, t;
            if (!g->radial) t = (ux * dx + uy * dy) / len + .5f;
            else if (g->circle) t = sqrtf(ux * ux + uy * uy) / len;
            else { float a = ux / (w / 1.41421f), b = uy / (h / 1.41421f); t = sqrtf(a * a + b * b); }
            if (g->repeat && at[n - 1] > at[0]) { float sp = at[n - 1] - at[0]; t = at[0] + (t - at[0]) - floorf((t - at[0]) / sp) * sp; }
            int k = 0;
            while (k < n && t >= at[k]) k++;
            u32 c = k == 0 ? g->s[0].c : k == n ? g->s[n - 1].c : mix2(g->s[k - 1].c, g->s[k].c, at[k] > at[k - 1] ? (t - at[k - 1]) / (at[k] - at[k - 1]) : 1);
            u32 a = c >> 24;
            if (box) a = (u32)((float)a * cover(box, px, py) + .5f);
            if (a) d[i] = blend(d[i], c, a);
        }
    }
}
/* ---- text ---- */
static void text(P *q, const Style *st, const u16 *s, int n, float x, float top, u32 c, int rtl, R clip)
{
    web_font f;
    web_rect r;
    int x0, y0, x1, y1;
    if (n <= 0 || !(c >> 24)) return;
    if (!area(q, clip, clip, &x0, &y0, &x1, &y1)) return;
    r.x0 = x0; r.y0 = y0; r.x1 = x1; r.y1 = y1;
    style_font(st, &f);
    u32 a = c >> 24;
    int ix = fl(x) + q->ox, iy = fl(top) + q->oy;
    if (a == 255) { q->p->host.draw_text(q->p->host.ctx, q->cv, &f, ix, iy, s, n, c & 0xFFFFFF, rtl, &r); return; }
    /* half transparent: drawn opaque, then mixed with what was there */
    int w = text_w(q->p, st, s, n) + f.px, h = f.px * 2;
    r.x0 = imax(r.x0, ix - f.px / 2); r.x1 = imin(r.x1, ix + w); r.y0 = imax(r.y0, iy - f.px / 4); r.y1 = imin(r.y1, iy + h);
    if (r.x0 >= r.x1 || r.y0 >= r.y1) return;
    int bw = r.x1 - r.x0, bh = r.y1 - r.y0;
    u32 *keep = wan(&q->p->mem, (size_t)bw * (size_t)bh, 4);
    for (int j = 0; j < bh; j++) memcpy(keep + (size_t)j * (size_t)bw, q->cv->px + (size_t)(r.y0 + j) * (size_t)q->cv->stride + r.x0, (size_t)bw * 4);
    q->p->host.draw_text(q->p->host.ctx, q->cv, &f, ix, iy, s, n, c & 0xFFFFFF, rtl, &r);
    for (int j = 0; j < bh; j++) { u32 *d = q->cv->px + (size_t)(r.y0 + j) * (size_t)q->cv->stride + r.x0, *k = keep + (size_t)j * (size_t)bw; for (int i = 0; i < bw; i++) d[i] = blend(k[i], d[i], a); }
    wf(&q->p->mem, keep);
}
static void text8(P *q, const Style *st, const char *s, float x, float top, u32 c, R clip) { int n; u16 *u = to_utf16(&q->p->mem, s, (int)strlen(s), &n); text(q, st, u, n, x, top, c, 0, clip); wf(&q->p->mem, u); }
static float width8(P *q, const Style *st, const char *s) { int n; u16 *u = to_utf16(&q->p->mem, s, (int)strlen(s), &n); int w = text_w(q->p, st, u, n); wf(&q->p->mem, u); return (float)w; }

/* ---- borders and backgrounds ------------------------------------------------------------------ */
static u32 shade(u32 c, int dark) { u32 o = c & 0xFF000000u; for (int sh = 0; sh < 24; sh += 8) { u32 v = c >> sh & 255; o |= (dark ? v * 2 / 3 : v) << sh; } return o; }
static void borders(P *q, const Style *s, const float *bw, float x, float y, float w, float h, const RR *rr, R clip)
{
    if (!(bw[0] || bw[1] || bw[2] || bw[3])) return;
    int even = 1;
    for (int i = 1; i < 4; i++) even &= bw[i] == bw[0] && s->bc[i] == s->bc[0] && s->bs[i] == s->bs[0];
    if (rr->round) {                                       /* the ring between the outer and the inner rounded box */
        RR in = { x + bw[3], y + bw[0], w - bw[1] - bw[3], h - bw[0] - bw[2], { 0, 0, 0, 0 }, 1 };
        in.r[0] = fmax2(0, rr->r[0] - fmax2(bw[0], bw[3])); in.r[1] = fmax2(0, rr->r[1] - fmax2(bw[0], bw[1])); in.r[2] = fmax2(0, rr->r[2] - fmax2(bw[2], bw[1])); in.r[3] = fmax2(0, rr->r[3] - fmax2(bw[2], bw[3]));
        int x0, y0, x1, y1;
        R r = { x, y, x + w, y + h };
        if (!area(q, r, clip, &x0, &y0, &x1, &y1)) return;
        for (int j = y0; j < y1; j++) {
            u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride;
            float py = (float)(j - q->oy) + .5f;
            for (int i = x0; i < x1; i++) {
                float px = (float)(i - q->ox) + .5f, a = cover(rr, px, py), b = in.w > 0 && in.h > 0 ? cover(&in, px, py) : 0;
                a -= b;
                if (a <= 0) continue;
                int side = 0;
                if (!even) { float dt = bw[0] ? (py - y) / bw[0] : 1e9f, db = bw[2] ? (y + h - py) / bw[2] : 1e9f, dl = bw[3] ? (px - x) / bw[3] : 1e9f, dr = bw[1] ? (x + w - px) / bw[1] : 1e9f, m = fmin2(fmin2(dt, db), fmin2(dl, dr)); side = m == dt ? 0 : m == db ? 2 : m == dl ? 3 : 1; }
                u32 c = s->bc[side];
                d[i] = blend(d[i], c, (u32)((float)(c >> 24) * a + .5f));
            }
        }
        return;
    }
    for (int i = 0; i < 4; i++) {
        float t = bw[i];
        if (t <= 0) continue;
        int st = s->bs[i], vert = i & 1;
        u32 c = s->bc[i];
        if (st == BS_INSET || st == BS_OUTSET || st == BS_GROOVE || st == BS_RIDGE) { int d = (st == BS_INSET || st == BS_GROOVE) == (i == 0 || i == 3); if (c == 0xFF000000u) c = 0xFF808080u; c = shade(c, d); }
        float bx = i == 1 ? x + w - t : x, by = i == 2 ? y + h - t : y, lw = vert ? t : w, lh = vert ? h : t;
        if (vert) { by += bw[0]; lh -= bw[0] + bw[2]; }
        if (st == BS_DASHED || st == BS_DOTTED) {
            float len = vert ? lh : lw, on = st == BS_DOTTED ? fmax2(t, 1) : fmax2(t * 3, 3), step = on * 2;
            float vis0 = fmax2(0, (vert ? clip.y0 - by : clip.x0 - bx)), k0 = floorf(vis0 / step);
            for (float k = k0 * step; k < len; k += step) { if ((vert ? by : bx) + k > (vert ? clip.y1 : clip.x1)) break; float l = fmin2(on, len - k); if (vert) fill(q, bx, by + k, t, l, c, clip); else fill(q, bx + k, by, l, t, c, clip); }
        } else if (st == BS_DOUBLE && t >= 3) {
            float a = floorf(t / 3 + .4f);
            if (vert) { fill(q, bx, by, a, lh, c, clip); fill(q, bx + t - a, by, a, lh, c, clip); } else { fill(q, bx, by, lw, a, c, clip); fill(q, bx, by + t - a, lw, a, c, clip); }
        } else fill(q, bx, by, lw, lh, c, clip);
    }
}
static void backdrop(P *q, const Style *s, float x, float y, float w, float h, const RR *rr, const float *bw, R clip)
{
    if (s->bgclip) return;                                 /* background-clip: text */
    if (s->bg >> 24) fill_rr(q, rr, s->bg, clip);
    const RR *mask = rr->round ? rr : NULL;
    if (s->grad && !s->bgimg) {
        float gw = s->bgsize_k || s->bgw.k == L_AUTO ? w : len_px(&s->bgw, w), gh = s->bgsize_k || s->bgh.k == L_AUTO ? h : len_px(&s->bgh, h);
        if (gw >= w - 1 && gh >= h - 1) { draw_gradient(q, s->grad, x, y, w, h, clip, mask); return; }
        if (gw < 1 || gh < 1) return;
        float px = x + len_px(&s->bgx, w - gw), py = y + len_px(&s->bgy, h - gh);
        R c2 = { x, y, x + w, y + h };
        c2 = cut(c2, clip);
        if (s->bgrep == 3) { draw_gradient(q, s->grad, px, py, gw, gh, c2, mask); return; }
        if (s->bgrep != 2) while (px > x) px -= gw;
        if (s->bgrep != 1) while (py > y) py -= gh;
        int guard = 0;
        for (float j = py; j < c2.y1; j += gh) { for (float i = px; i < c2.x1; i += gw) { if (i + gw >= c2.x0 && j + gh >= c2.y0) draw_gradient(q, s->grad, i, j, gw, gh, c2, mask); if (s->bgrep == 2 || ++guard > 20000) break; } if (s->bgrep == 1 || guard > 20000) break; }
        return;
    }
    Image *im = s->bgimg;
    if (!im || im->state != 2) return;
    x += bw[3]; y += bw[0]; w -= bw[1] + bw[3]; h -= bw[0] + bw[2];
    float iw = zpx(q->p, (float)im->w), ih = zpx(q->p, (float)im->h), gw = iw, gh = ih;
    if (w <= 0 || h <= 0) return;
    if (s->bgsize_k) { float k = s->bgsize_k == 1 ? fmax2(w / iw, h / ih) : fmin2(w / iw, h / ih); gw = iw * k; gh = ih * k; }
    else if (s->bgw.k != L_AUTO || s->bgh.k != L_AUTO) { gw = s->bgw.k == L_AUTO ? -1 : len_px(&s->bgw, w); gh = s->bgh.k == L_AUTO ? -1 : len_px(&s->bgh, h); if (gw < 0) gw = gh * iw / ih; if (gh < 0) gh = gw * ih / iw; }
    if (gw < .5f || gh < .5f) return;
    float px = x + len_px(&s->bgx, w - gw), py = y + len_px(&s->bgy, h - gh);
    R c2 = { x, y, x + w, y + h };
    c2 = cut(c2, clip);
    if (none(c2)) return;
    int rx = s->bgrep == 0 || s->bgrep == 1, ry = s->bgrep == 0 || s->bgrep == 2, guard = 0;
    if (rx) { px = c2.x0 - fmodf(c2.x0 - px, gw); while (px > c2.x0) px -= gw; }
    if (ry) { py = c2.y0 - fmodf(c2.y0 - py, gh); while (py > c2.y0) py -= gh; }
    for (float j = py; j < c2.y1; j += gh) { for (float i = px; i < c2.x1; i += gw) { draw_image(q, im, i, j, gw, gh, c2, mask); if (!rx || ++guard > 40000) break; } if (!ry || guard > 40000) break; }
}
/* background, borders, shadow and outline of a box whose corner is at x, y */
static void decorate(P *q, Box *b, float x, float y, R clip)
{
    const Style *s = b->st;
    if (!s->visible || b->is_root) return;
    float w = b->w, h = b->h;
    if (b->type == B_TABLE) { y += b->capt; h -= b->capt + b->capb; }
    if (q->hit) {
        if (q->hx >= fmax2(x, clip.x0) && q->hx < fmin2(x + w, clip.x1) && q->hy >= fmax2(y, clip.y0) && q->hy < fmin2(y + h, clip.y1) && !s->pointer_none && b->node && b->node->type == ND_ELEM) {
            q->hit->box = b; q->hit->node = b->node; q->hit->lx = q->hx - x; q->hit->ly = q->hy - y; q->hit->on_text = 0;
        }
        return;
    }
    RR rr;
    make_rr(s, x, y, w, h, &rr);
    if (s->has_shadow) shadow(q, s, &rr, clip);
    if (!(b->node && (b->node == doc_elem(q->p) || (b->node == doc_body(q->p) && !(doc_elem(q->p)->st->bg >> 24) && !doc_elem(q->p)->st->bgimg && !doc_elem(q->p)->st->grad)) && !b->pseudo && !b->anon)) backdrop(q, s, x, y, w, h, &rr, b->b, clip);
    borders(q, s, b->b, x, y, w, h, &rr, clip);
    if (s->ols && s->olw > 0) {
        float o = s->olo + s->olw;
        Style t = *s;
        float bw[4];
        for (int i = 0; i < 4; i++) { bw[i] = s->olw; t.bc[i] = s->olc; t.bs[i] = s->ols; }
        RR r2 = rr;
        r2.x -= o; r2.y -= o; r2.w += 2 * o; r2.h += 2 * o;
        for (int i = 0; i < 4; i++) if (r2.r[i] > 0) r2.r[i] += o;
        borders(q, &t, bw, r2.x, r2.y, r2.w, r2.h, &r2, clip);
    }
    if (b->marker) {
        int asc, desc;
        font_metrics(q->p, s, &asc, &desc);
        Box *k = b;
        float ly = 0, ky = 0;
        while (k && !k->nln) { Box *c = k->first; while (c && (c->type == B_TEXT || c->type == B_INLINE || c->type == B_BR || c->st->pos >= POS_ABS || c->st->flt)) c = c->next; if (c) ky += c->y; k = c; }
        ly = k ? ky + k->ln[0].base : b->b[0] + b->p[0] + (float)asc;
        float em = s->font_px, r = em * .18f, cy = y + ly - em * .28f, cx = s->rtl ? x + b->w + em * .9f : x - em * .9f;
        if (b->marker == LS_DISC || b->marker == LS_CIRCLE) { RR c = { cx - r, cy - r, 2 * r, 2 * r, { r, r, r, r }, 1 }; if (b->marker == LS_DISC) fill_rr(q, &c, s->color, clip); else { Style t = *s; float bw[4] = { 1, 1, 1, 1 }; for (int i = 0; i < 4; i++) { t.bc[i] = s->color; t.bs[i] = BS_SOLID; } borders(q, &t, bw, c.x, c.y, c.w, c.h, &c, clip); } }
        else if (b->marker == LS_SQUARE) fill(q, cx - r, cy - r, 2 * r, 2 * r, s->color, clip);
        else { char t[40]; extern int list_marker_text(int type, int v, char *o); list_marker_text(b->marker, b->item_no, t); strcat(t, "."); float tw = width8(q, s, t); text8(q, s, t, s->rtl ? x + b->w + em * .4f : x - tw - em * .4f, y + ly - (float)asc, s->color, clip); }
    }
}

/* ---- form fields -------------------------------------------------------------------------------------- */
int input_kind(Node *n)
{
    static const struct { const char *n; u8 k; } t[] = { { "password", IN_PASSWORD }, { "checkbox", IN_CHECK }, { "radio", IN_RADIO }, { "submit", IN_SUBMIT }, { "reset", IN_RESET }, { "button", IN_BUTTON }, { "hidden", IN_HIDDEN }, { "file", IN_FILE }, { "image", IN_IMAGE }, { "range", IN_RANGE }, { "color", IN_COLOR } };
    const char *v = attr(n, N_type);
    if (n->name != N_input) return IN_TEXT;
    if (v) for (int i = 0; i < COUNT(t); i++) if (ieq(v, t[i].n)) return t[i].k;
    return IN_TEXT;
}
int is_text_field(Node *n) { return n && n->type == ND_ELEM && !n->ns && (n->name == N_textarea || (n->name == N_input && (input_kind(n) == IN_TEXT || input_kind(n) == IN_PASSWORD))); }
const char *field_text(Node *n, int *ph)
{
    const char *v = field_value(n), *a;
    if (ph) *ph = 0;
    int k = input_kind(n);
    if (k == IN_SUBMIT && !attr(n, N_value)) return "Submit";
    if (k == IN_RESET && !attr(n, N_value)) return "Reset";
    if (k == IN_FILE) return "Choose file (not supported)";
    if (is_text_field(n) && !*v && (a = attr(n, N_placeholder))) { if (ph) *ph = 1; return a; }
    return v;
}
/* the lines of a text field: where each begins in its (UTF-8) text; wrapped at w for a textarea. Returns their number; o[n] = the end */
int field_lines(Page *p, Node *n, const Style *st, float w, int **o)
{
    const char *s = field_value(n);
    int len = (int)strlen(s), c = 0, cap = 0, *l = NULL;
    GROW(&p->mem, l, c, cap); l[c++] = 0;
    if (n->name == N_textarea) {
        float x = 0;
        int sp = -1;
        for (int i = 0; i < len; ) {
            int b = i, cp = utf8_next(s, len, &i);
            if (cp == '\n') { GROW(&p->mem, l, c, cap); l[c++] = i; x = 0; sp = -1; continue; }
            u16 u[2];
            int un = 1;
            if (cp >= 0x10000) { u[0] = (u16)(0xD800 + ((cp - 0x10000) >> 10)); u[1] = (u16)(0xDC00 + ((cp - 0x10000) & 1023)); un = 2; } else u[0] = (u16)cp;
            float a = (float)text_w(p, st, u, un);
            if (x + a > w && b > l[c - 1] && cp != ' ' && st->wspace != WS_NOWRAP && st->wspace != WS_PRE) { int br = sp > l[c - 1] ? sp : b; GROW(&p->mem, l, c, cap); l[c++] = br; i = br; x = 0; sp = -1; continue; }
            x += a;
            if (cp == ' ') sp = i;
        }
    }
    GROW(&p->mem, l, c, cap); l[c] = len;
    *o = l;
    return c;
}
/* the text as it is shown (bullets for passwords) of bytes a..b */
static u16 *shown(Page *p, Node *n, const char *s, int a, int b, int *un)
{
    u16 *u = to_utf16(&p->mem, s + a, b - a, un);
    if (input_kind(n) == IN_PASSWORD && s == field_value(n)) for (int i = 0; i < *un; i++) u[i] = 0x2022;
    while (*un && (u[*un - 1] == '\n' || u[*un - 1] == '\r')) --*un;
    return u;
}
float field_x(Page *p, Node *n, const Style *st, int a, int b) { int un; u16 *u = shown(p, n, field_value(n), a, b, &un); int w = text_w(p, st, u, un); wf(&p->mem, u); return (float)w; }
static float field_lh(Page *p, const Style *st) { int a, d; font_metrics(p, st, &a, &d); float h = (float)(a + d); return st->line_k == 1 ? fmax2(h, st->line_h * st->font_px) : st->line_k == 2 ? fmax2(st->line_h, 1) : h; }
/* the byte offset nearest to a point (from the box's corner) */
int field_at(Page *p, Box *b, float lx, float ly)
{
    Node *n = b->node;
    const Style *st = b->st;
    float cw = b->w - b->p[1] - b->p[3] - b->b[1] - b->b[3], lh = field_lh(p, st);
    int *l, nl = field_lines(p, n, st, cw, &l), k = 0;
    lx += (float)n->scroll_x - b->p[3] - b->b[3]; ly += (float)n->scroll_y - b->p[0] - b->b[0];
    if (n->name == N_textarea) k = (int)floorf(ly / lh);
    k = k < 0 ? 0 : k >= nl ? nl - 1 : k;
    const char *s = field_value(n);
    int at = l[k], end = k + 1 < nl ? l[k + 1] : l[nl], best = at;
    float x = 0;
    while (at < end) {
        int i = at;
        if (s[at] == '\n') break;
        utf8_next(s, end, &i);
        float w = field_x(p, n, st, at, i);
        if (lx < x + w / 2) break;
        x += w; at = best = i;
    }
    wf(&p->mem, l);
    return best;
}
static void field_caret_visible(Page *p, Box *b, int *l, int nl, float cw, float ch, float lh)
{
    Node *n = b->node;
    int c = n->caret, k = nl - 1;
    while (k > 0 && l[k] > c) k--;
    float x = field_x(p, n, b->st, l[k], c);
    if (n->name == N_textarea) { float y = (float)k * lh; if (y < (float)n->scroll_y) n->scroll_y = (int)y; if (y + lh > (float)n->scroll_y + ch) n->scroll_y = (int)(y + lh - ch); n->scroll_x = 0; }
    else { if (x < (float)n->scroll_x) n->scroll_x = (int)fmax2(0, x - cw / 3); if (x > (float)n->scroll_x + cw - 1) n->scroll_x = (int)(x - cw + 1); }
}
static void field(P *q, Box *b, float x, float y, R clip)
{
    Page *p = q->p;
    Node *n = b->node;
    const Style *s = b->st;
    float cx = x + b->b[3] + b->p[3], cy = y + b->b[0] + b->p[0], cw = b->w - b->b[1] - b->b[3] - b->p[1] - b->p[3], ch = b->h - b->b[0] - b->b[2] - b->p[0] - b->p[2];
    int asc, desc, kind = input_kind(n), dis = is_disabled(n);
    font_metrics(p, s, &asc, &desc);
    float th = (float)(asc + desc);
    u32 ac = 0xFFC8640Fu, line = dis ? 0xFFB8ACA0u : 0xFF7A6858u;
    R in = { cx, y + b->b[0], cx + cw, y + b->h - b->b[2] };
    in = cut(in, clip);
    if (n->name == N_input && (kind == IN_CHECK || kind == IN_RADIO)) {
        if (s->appearance_none) return;
        float d = fmin2(b->w, b->h), r = kind == IN_RADIO ? d / 2 : fmin2(3, d / 4);
        RR o = { x + (b->w - d) / 2, y + (b->h - d) / 2, d, d, { r, r, r, r }, 1 }, i = o;
        i.x++; i.y++; i.w -= 2; i.h -= 2;
        for (int k = 0; k < 4; k++) i.r[k] = fmax2(0, r - 1);
        fill_rr(q, &o, n->checked && !dis ? ac : line, clip);
        if (kind == IN_RADIO || !n->checked) fill_rr(q, &i, 0xFFFFFFFFu, clip); else if (dis) fill_rr(q, &i, 0xFFD8CEC4u, clip);
        if (n->checked && kind == IN_RADIO) { RR m = { o.x + d * .25f, o.y + d * .25f, d * .5f, d * .5f, { d * .25f, d * .25f, d * .25f, d * .25f }, 1 }; fill_rr(q, &m, dis ? line : ac, clip); }
        if (n->checked && kind == IN_CHECK) for (int k = 0; k < 40; k++) { float t = (float)k / 39, px = t < .35f ? .22f + t / .35f * .2f : .42f + (t - .35f) / .65f * .36f, py = t < .35f ? .5f + t / .35f * .22f : .72f - (t - .35f) / .65f * .44f, w = fmax2(1.5f, d * .13f); fill(q, o.x + px * d - w / 2, o.y + py * d - w / 2, w, w, 0xFFFFFFFFu, clip); }
        return;
    }
    if (n->name == N_input && kind == IN_RANGE) {
        double lo = attr(n, N_min) ? atof(attr(n, N_min)) : 0, hi = attr(n, N_max) ? atof(attr(n, N_max)) : 100, v = *field_value(n) ? atof(field_value(n)) : (lo + hi) / 2;
        float t = hi > lo ? (float)((v - lo) / (hi - lo)) : 0, r = b->h / 2 - 1;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        RR bar = { x, y + b->h / 2 - 2, b->w, 4, { 2, 2, 2, 2 }, 1 }, k = { x + t * (b->w - 2 * r), y + 1, 2 * r, 2 * r, { r, r, r, r }, 1 };
        fill_rr(q, &bar, 0xFFCDBFB0u, clip); fill_rr(q, &k, ac, clip);
        return;
    }
    if (n->name == N_input && kind == IN_COLOR) { u32 c; if (!css_color(field_value(n), &c)) c = 0xFF000000u; fill(q, cx, cy, cw, ch, c, clip); return; }
    if (n->name == N_select) {
        const char *sz = attr(n, N_size);
        int multi = attr(n, N_multiple) || (sz && atoi(sz) > 1), cur = select_index(n);
        if (multi) {
            for (int k = 0; ; k++) {
                Node *o = select_option(n, k);
                float ly = cy + (float)k * th - (float)n->scroll_y;
                if (!o || ly > in.y1) break;
                if (ly + th < in.y0) continue;
                if (o->checked) fill(q, cx - b->p[3], ly, b->w - b->b[1] - b->b[3], th, 0xFFF3C9A0u, in);
                char *t = node_text_content(o, NULL), *u = collapse_ws(&p->mem, t);
                text8(q, s, u, cx, ly, s->color, in); wf(&p->mem, u); wf(&p->mem, t);
            }
            return;
        }
        Node *o = cur >= 0 ? select_option(n, cur) : NULL;
        if (o) { char *t = node_text_content(o, NULL), *u = collapse_ws(&p->mem, t); text8(q, s, u, cx, cy + (ch - th) / 2, s->color, in); wf(&p->mem, u); wf(&p->mem, t); }
        if (!s->appearance_none) { float ax = x + b->w - 13, ay = y + b->h / 2 - 1; for (int k = 0; k < 4; k++) fill(q, ax + (float)k, ay + (float)k, (float)(8 - 2 * k), 1, line, clip); }
        return;
    }
    if (n->name == N_progress || n->name == N_meter) {
        double hi = attr(n, N_max) ? atof(attr(n, N_max)) : 1, v = attr(n, N_value) ? atof(attr(n, N_value)) : 0;
        float t = hi > 0 ? (float)(v / hi) : 0, r = fmin2(b->h / 2, 6);
        RR bar = { x, y, b->w, b->h, { r, r, r, r }, 1 }, k = bar;
        k.w *= t < 0 ? 0 : t > 1 ? 1 : t;
        fill_rr(q, &bar, 0xFFE2D8CDu, clip); if (k.w > 1) fill_rr(q, &k, ac, clip);
        return;
    }
    int ph;
    const char *t = field_text(n, &ph);
    if (!is_text_field(n)) { float w = width8(q, s, t); text8(q, s, t, cx + (cw - w) / 2, cy + (ch - th) / 2, s->color, in); return; }
    if (ph) text8(q, s, t, cx, n->name == N_textarea ? cy : cy + (ch - th) / 2, 0xFF8A7B6Du, in);
    int *l, nl = field_lines(p, n, s, cw, &l), focus = p->focus == n && p->win_focus, len = (int)strlen(field_value(n));
    if (n->caret > len) n->caret = len;
    if (n->sel > len) n->sel = len;
    float lh = field_lh(p, s);
    if (p->focus == n) field_caret_visible(p, b, l, nl, cw, ch, lh);
    else if (n->name != N_textarea) n->scroll_x = 0;
    int a = imin(n->caret, n->sel), z = imax(n->caret, n->sel);
    for (int k = 0; k < nl; k++) {
        float ly = n->name == N_textarea ? cy + (float)k * lh - (float)n->scroll_y + (lh - th) / 2 : cy + (ch - th) / 2, lx = cx - (float)n->scroll_x;
        if (ly > in.y1 || ly + lh < in.y0) continue;
        int e = l[k + 1], un;
        if (p->focus == n && a < z && a < e && z > l[k]) { float x0 = field_x(p, n, s, l[k], imax(a, l[k])), x1 = field_x(p, n, s, l[k], imin(z, e)); fill(q, lx + x0, ly, fmax2(x1 - x0, 3), th, 0xFFF3C08Au, in); }
        if (!ph && e > l[k]) { u16 *u = shown(p, n, field_value(n), l[k], e, &un); text(q, s, u, un, lx, ly, s->color, s->rtl, in); wf(&p->mem, u); }
        if (focus && p->caret_on && n->caret >= l[k] && (n->caret < e || k == nl - 1)) { float x0 = field_x(p, n, s, l[k], n->caret); R c2 = in; c2.x0 -= 1; c2.x1 += 2; fill(q, lx + x0, ly, 1, th, s->color, cut(c2, clip)); }
    }
    wf(&p->mem, l);
}
static void replaced(P *q, Box *b, float x, float y, R clip)
{
    Page *p = q->p;
    Node *n = b->node;
    const Style *s = b->st;
    if (!s->visible || q->hit) return;
    float cx = x + b->b[3] + b->p[3], cy = y + b->b[0] + b->p[0], cw = b->w - b->b[1] - b->b[3] - b->p[1] - b->p[3], ch = b->h - b->b[0] - b->b[2] - b->p[0] - b->p[2];
    if (cw <= 0 || ch <= 0) return;
    if ((n->name == N_img || (n->name == N_input && input_kind(n) == IN_IMAGE)) && !n->ns) {
        Image *im = n->img;
        if (im && im->state == 2) {
            float w = cw, h = ch, iw = zpx(p, (float)im->w), ih = zpx(p, (float)im->h);
            if (s->objfit) { float k = s->objfit == 1 || s->objfit == 4 ? fmin2(cw / iw, ch / ih) : s->objfit == 2 ? fmax2(cw / iw, ch / ih) : 1; if (s->objfit == 4 && k > 1) k = 1; w = iw * k; h = ih * k; }
            RR rr;
            make_rr(s, x, y, b->w, b->h, &rr);
            R box = { cx, cy, cx + cw, cy + ch };
            draw_image(q, im, cx + len_px(&s->objx, cw - w), cy + len_px(&s->objy, ch - h), w, h, cut(clip, box), rr.round ? &rr : NULL);
        } else if (im && im->state == 3) {
            const char *a = attr(n, N_alt);
            if (cw > 8 && ch > 8 && !(a && !*a)) { fill(q, cx, cy, cw, 1, 0xFFC9BBADu, clip); fill(q, cx, cy + ch - 1, cw, 1, 0xFFC9BBADu, clip); fill(q, cx, cy, 1, ch, 0xFFC9BBADu, clip); fill(q, cx + cw - 1, cy, 1, ch, 0xFFC9BBADu, clip); }
            if (a) { R in = { cx + 2, cy, cx + cw - 2, cy + ch }; text8(q, s, a, cx + 4, cy + 2, s->color, cut(in, clip)); }
        }
        return;
    }
    if (n->ns) { int x0, y0, x1, y1; R r = { cx, cy, cx + cw, cy + ch }; if (area(q, r, clip, &x0, &y0, &x1, &y1)) { web_rect c = { x0, y0, x1, y1 }; svg_paint(p, q->cv, n, cx + (float)q->ox, cy + (float)q->oy, cw, ch, c, s->color); } return; }
    if (n->name == N_iframe || n->name == N_video || n->name == N_audio || n->name == N_embed || n->name == N_object) {
        const char *src = attr(n, N_src);
        char t[300];
        fill(q, cx, cy, cw, ch, 0xFFF1E9E0u, clip);
        snprintf(t, sizeof t, "%s%s%.200s", n->name == N_iframe ? "Frame (not shown)" : n->name == N_audio ? "Sound (not played)" : n->name == N_video ? "Video (not played)" : "Object (not shown)", src ? ": " : "", src ? src : "");
        Style st = *s;
        st.font_px = zpx(p, 12); st.family = WEB_SANS; st.weight = 400; st.italic = 0; st.letter = 0;
        R in = { cx, cy, cx + cw, cy + ch };
        text8(q, &st, t, cx + 6, cy + 5, 0xFF7A6858u, cut(in, clip));
        return;
    }
    if (n->name == N_canvas) return;
    field(q, b, x, y, clip);
}

/* ---- lines of text ------------------------------------------------------------------------------------------ */
static int sel_range(Page *p, int ord, int *a, int *z)       /* what is selected of block ord */
{
    SelPt s = p->sel0, e = p->sel1;
    if (s.blk < 0 || e.blk < 0) return 0;
    if (s.blk > e.blk || (s.blk == e.blk && s.at > e.at)) { SelPt t = s; s = e; e = t; }
    if (ord < s.blk || ord > e.blk) return 0;
    *a = ord == s.blk ? s.at : 0; *z = ord == e.blk ? e.at : 1 << 30;
    return *a < *z;
}
static int decor_of(const Box *b, const Box *stop, u32 *c)
{
    int d = 0;
    for (const Box *q = b->parent; q; q = q->parent) {
        if (q->st->decor && !(d & q->st->decor)) *c = q->st->decor_c;
        d |= q->st->decor;
        if (q->type != B_INLINE && (q->atomic || q->st->flt || q->st->pos >= POS_ABS)) break;
        (void)stop;
    }
    return d;
}
static float inline_opacity(const Box *b) { float o = 1; for (const Box *q = b->parent; q && q->type == B_INLINE; q = q->parent) o *= q->st->opacity; return o; }
static void unit(P *q, Box *b, float x, float y, R clip, R aclip, int ctx);
static void one_text(P *q, Box *b, Frag *f, float x, float y, R clip)
{
    Page *p = q->p;
    const Style *s = f->st;
    if (!s->visible) return;
    u32 c = s->color, dc = s->color;
    int d = decor_of(f->box, b, &dc), sa, sz;
    float fx = x + f->x, fy = y + f->y, op = inline_opacity(f->box);
    if (op < 1) { c = (c & 0xFFFFFF) | (u32)((float)(c >> 24) * op) << 24; dc = (dc & 0xFFFFFF) | (u32)((float)(dc >> 24) * op) << 24; }
    for (int m = 0; m < p->nmatch; m++) if (p->matches[m].blk == b->ord && p->matches[m].a < f->a + f->n && p->matches[m].a + p->matches[m].n > f->a) {
        int a = imax(p->matches[m].a, f->a), z = imin(p->matches[m].a + p->matches[m].n, f->a + f->n);
        float x0 = (float)text_w(p, s, b->txt + f->a, a - f->a), x1 = (float)text_w(p, s, b->txt + f->a, z - f->a);
        if (f->level & 1) { float t = f->w - x0; x0 = f->w - x1; x1 = t; }
        fill(q, fx + x0, fy, x1 - x0, f->h, m == p->cur_match ? 0xFFF08A2Eu : 0xFFFFE08Au, clip);
    }
    if (sel_range(p, b->ord, &sa, &sz) && sa < f->a + f->n && sz > f->a) {
        sa = imax(sa, f->a); sz = imin(sz, f->a + f->n);
        float x0 = sa == f->a ? 0 : (float)text_w(p, s, b->txt + f->a, sa - f->a), x1 = sz == f->a + f->n ? f->w : (float)text_w(p, s, b->txt + f->a, sz - f->a);
        if (f->level & 1) { float t = f->w - x0; x0 = f->w - x1; x1 = t; }
        fill(q, fx + x0, fy, x1 - x0, f->h, 0xFFF3C08Au, clip);
        if ((c & 0xFF) + (c >> 8 & 0xFF) * 2 + (c >> 16 & 0xFF) > 700) c = 0xFF231A13u;       /* light text would vanish on it */
    }
    int i = f->a, e = f->a + f->n;
    if (s->letter != 0 || s->word != 0) {
        float cx = fx;
        while (i < e) { int m = i + 1 < e && b->txt[i + 1] >= 0xDC00 && b->txt[i + 1] < 0xE000 ? 2 : 1; text(q, s, b->txt + i, m, cx, fy, c, f->level & 1, clip); Style t = *s; t.letter = 0; t.word = 0; cx += (float)text_w(p, &t, b->txt + i, m) + s->letter + (b->txt[i] == ' ' ? s->word : 0); i += m; }
    } else {
        while (i < e) {                                    /* direction marks and soft hyphens are not drawn */
            int k = i;
            while (k < e && b->txt[k] != 0xAD && b->txt[k] != 0x200B && !(b->txt[k] >= 0x202A && b->txt[k] <= 0x202E) && !(b->txt[k] >= 0x2066 && b->txt[k] <= 0x2069)) k++;
            if (k > i) text(q, s, b->txt + i, k - i, i == f->a ? fx : fx + (float)text_w(p, s, b->txt + f->a, i - f->a), fy, c, f->level & 1, clip);
            i = k + 1;
        }
        if (f->hyphen) { u16 h = '-'; text(q, s, &h, 1, fx + f->w, fy, c, 0, clip); }
    }
    if (d) {
        int asc, desc;
        font_metrics(p, s, &asc, &desc);
        float t = fmax2(1, floorf(s->font_px / 14)), base = fy + (float)asc;
        if (d & 1) fill(q, fx, base + fmax2(1, floorf(s->font_px * .09f)), f->w, t, dc, clip);
        if (d & 2) fill(q, fx, fy, f->w, t, dc, clip);
        if (d & 4) fill(q, fx, base - floorf(s->font_px * .28f), f->w, t, dc, clip);
    }
}
static Node *elem_of(Box *b) { while (b && !(b->node && b->node->type == ND_ELEM)) b = b->parent; return b ? b->node : NULL; }
static void lines(P *q, Box *b, float x, float y, R clip, R aclip)
{
    for (int i = 0; i < b->nln; i++) {
        Line *l = &b->ln[i];
        float top = y + l->y - l->h, bot = y + l->y + 2 * l->h;
        if (!q->hit && (top > clip.y1 || bot < clip.y0)) { int tall = 0; for (int k = l->f0; k < l->f0 + l->nf; k++) tall |= b->fr[k].k == F_ATOM && (b->fr[k].box->oy1 > b->fr[k].h || b->fr[k].box->oy0 < 0); if (!tall) continue; }
        for (int k = l->f0; k < l->f0 + l->nf; k++) {      /* boxes behind the text, outer ones first (they were closed last) */
            Frag *f = &b->fr[l->f0 + l->nf - 1 - (k - l->f0)];
            if (f->k != F_INLINE || !f->st->visible) continue;
            float fx = x + f->x, fy = y + f->y;
            if (q->hit) { if (q->hx >= fmax2(fx, clip.x0) && q->hx < fmin2(fx + f->w, clip.x1) && q->hy >= fmax2(fy, clip.y0) && q->hy < fmin2(fy + f->h, clip.y1) && !f->st->pointer_none) { q->hit->box = f->box; q->hit->node = f->box->node; q->hit->on_text = 0; } continue; }
            RR rr;
            float bw[4] = { f->st->bw[0], f->last_ ? f->st->bw[1] : 0, f->st->bw[2], f->first ? f->st->bw[3] : 0 };
            make_rr(f->st, fx, fy, f->w, f->h, &rr);
            if (f->st->has_shadow) shadow(q, f->st, &rr, clip);
            backdrop(q, f->st, fx, fy, f->w, f->h, &rr, bw, clip);
            borders(q, f->st, bw, fx, fy, f->w, f->h, &rr, clip);
            if (f->st->ols && f->st->olw > 0) { Style t = *f->st; float o = t.olw + t.olo, w4[4]; for (int z = 0; z < 4; z++) { w4[z] = t.olw; t.bc[z] = t.olc; t.bs[z] = t.ols; } RR r2 = rr; r2.x -= o; r2.y -= o; r2.w += 2 * o; r2.h += 2 * o; borders(q, &t, w4, r2.x, r2.y, r2.w, r2.h, &r2, clip); }
        }
        for (int k = l->f0; k < l->f0 + l->nf; k++) {
            Frag *f = &b->fr[k];
            if (f->k == F_TEXT) {
                float fx = x + f->x, fy = y + f->y;
                if (q->hit) {
                    if (q->hx >= fmax2(fx, clip.x0) && q->hx < fmin2(fx + f->w, clip.x1) && q->hy >= fmax2(fmin2(fy, y + l->y), clip.y0) && q->hy < fmin2(fmax2(fy + f->h, y + l->y + l->h), clip.y1) && f->st->visible && !f->st->pointer_none) { q->hit->node = elem_of(f->box); q->hit->box = f->box; q->hit->blk = b->ord; q->hit->on_text = 1; }
                } else if (fx < clip.x1 && fx + f->w > clip.x0) one_text(q, b, f, x, y, clip);
            } else if (f->k == F_ATOM && f->box->st->pos != POS_REL && f->box->st->opacity >= 1 && f->box->st->pos != POS_STICKY) unit(q, f->box, x + f->box->x + len_px(&f->box->st->tx, f->box->w), y + f->box->y + len_px(&f->box->st->ty, f->box->h), clip, aclip, 0);
        }
        if (q->hit && q->hy >= y + l->y && q->hy < y + l->y + l->h && q->hx >= clip.x0 && q->hx < clip.x1 && q->hit->blk < 0) q->hit->blk = -2 - b->ord;
    }
}

/* ---- the order of painting ------------------------------------------------------------------------------------- */
static int stacked(const Box *b) { const Style *s = b->st; return b->type != B_TEXT && b->type != B_INLINE && b->type != B_BR && b->type != B_COL && (s->pos != POS_STATIC || s->opacity < 1 || ((s->tx.v != 0 || s->tx.pct != 0 || s->ty.v != 0 || s->ty.pct != 0 || s->tx.k == L_EXPR || s->ty.k == L_EXPR))); }
static int own_context(const Box *b) { const Style *s = b->st; return s->has_z || s->opacity < 1 || s->pos == POS_FIXED || s->pos == POS_STICKY || s->tx.v != 0 || s->tx.pct != 0 || s->ty.v != 0 || s->ty.pct != 0 || (b->parent && (b->parent->type == B_FLEX || b->parent->type == B_GRID) && s->has_z); }
static R pad_box(const Box *b, float x, float y) { R r = { x + b->b[3], y + b->b[0], x + b->w - b->b[1], y + b->h - b->b[2] }; return r; }
static R inner_clip(const Box *b, float x, float y, R clip)
{
    if (b->is_root || (b->st->ovx == OV_VISIBLE && b->st->ovy == OV_VISIBLE) || b->type == B_REPL) return clip;
    if (b->node && b->node->type == ND_ELEM && (b->node->name == N_html || b->node->name == N_body) && !b->pseudo && !b->anon) return clip;      /* they give it to the viewport */
    return cut(clip, pad_box(b, x, y));
}
static void origin(const Box *b, float *x, float *y) { if (box_scrolls(b) && b->node->name != N_html && b->node->name != N_body) { *x -= (float)b->node->scroll_x; *y -= (float)b->node->scroll_y; } }
typedef struct { Box *b; float x, y; R clip, aclip; int z, n; } St;
typedef struct { St *s; int n, cap; } Stk;
static void sticky(P *q, const Box *c, const Box *ref, float ry, R clip, float *y)
{
    (void)q;
    if (c->st->pos != POS_STICKY || c->st->inset[TOP].k == L_AUTO) return;
    float top = fmax2(clip.y0, 0) + len_px(&c->st->inset[TOP], 0), end = ry + ref->h - ref->p[2] - ref->b[2] - c->h;
    if (*y < top) *y = fmax2(*y, fmin2(top, end));
}
/* the positioned boxes below b that belong to its stacking context; x, y: b's corner */
static void collect(P *q, Box *b, Box *ref, float x, float y, R clip, R aclip, Stk *o)
{
    if (!stack_ok(&q->p->mem)) return;
    for (Box *c = b->first; c; c = c->next) {
        if (c->type == B_TEXT || c->type == B_BR || c->type == B_COL) continue;
        if (c->type == B_INLINE) { collect(q, c, ref, x, y, clip, aclip, o); continue; }
        float dx, dy, cx, cy;
        box_shift(c, &dx, &dy);
        cx = x + c->x + dx; cy = y + c->y + dy;
        R cl = clip, ac = aclip;
        int st = stacked(c);
        if (c->st->pos == POS_FIXED) { cx = c->x + dx; cy = c->y + dy; R v = { 0, 0, (float)q->vw, (float)q->vh }; cl = ac = v; }
        else if (c->st->pos == POS_ABS) cl = aclip;
        sticky(q, c, ref, y, clip, &cy);
        if (st) {
            GROW(&q->p->mem, o->s, o->n, o->cap);
            St *s = &o->s[o->n];
            s->b = c; s->x = cx; s->y = cy; s->clip = cl; s->aclip = cl; s->z = c->st->has_z ? c->st->z : 0; s->n = o->n; o->n++;
            ac = cl;                                       /* it is the containing block of absolute boxes inside */
            if (own_context(c)) continue;
        }
        if (cl.x0 >= cl.x1 || cl.y0 >= cl.y1) { if (!c->oof_first) continue; }
        R in = inner_clip(c, cx, cy, cl);
        if (c->st->pos != POS_STATIC) ac = in;
        float ix = cx, iy = cy;
        origin(c, &ix, &iy);
        collect(q, c, c, ix, iy, in, ac, o);
    }
}
static int st_cmp(const void *a, const void *b) { const St *x = a, *y = b; return x->z != y->z ? (x->z < y->z ? -1 : 1) : x->n - y->n; }
/* the normal content of b in three passes: 1 backgrounds of blocks, 2 floats, 3 text and what stands in lines */
static void phase(P *q, Box *b, float x, float y, R clip, R aclip, int ph)
{
    if (!stack_ok(&q->p->mem) || none(clip)) return;
    if (b->type == B_REPL) { if (ph == 3) replaced(q, b, x, y, clip); return; }
    R in = inner_clip(b, x, y, clip);
    float ix = x, iy = y;
    origin(b, &ix, &iy);
    if (b->inl_ctx) {
        if (ph == 2) { for (int i = 0; i < b->nitems; i++) if (b->items[i].k == I_FLOAT && !stacked(b->items[i].b)) { Box *f = b->items[i].b; unit(q, f, ix + f->x, iy + f->y, in, aclip, 0); } }
        else if (ph == 3) lines(q, b, ix, iy, in, aclip);
        return;
    }
    for (Box *c = b->first; c; c = c->next) {
        if (c->type == B_TEXT || c->type == B_INLINE || c->type == B_BR || c->type == B_COL || stacked(c)) continue;
        float cx = ix + c->x, cy = iy + c->y;
        if (cx + c->ox1 < in.x0 || cx + c->ox0 > in.x1 || cy + c->oy1 < in.y0 || cy + c->oy0 > in.y1) continue;
        if (c->st->flt) { if (ph == 2) unit(q, c, cx, cy, in, aclip, 0); continue; }
        if (b->type == B_FLEX || b->type == B_GRID) { if (ph == 3) unit(q, c, cx, cy, in, aclip, 0); continue; }
        if (ph == 1) decorate(q, c, cx, cy, in);
        phase(q, c, cx, cy, in, aclip, ph);
    }
}
static void scrollbar(P *q, Box *b, float x, float y, R clip)
{
    if (q->hit || !box_scrolls(b) || b->st->ovy == OV_HIDDEN || b->type == B_REPL) return;
    float vh = b->h - b->b[0] - b->b[2], ch = b->cont_h - b->b[0];
    if (ch <= vh + 1 || vh < 20) return;
    float t = fmax2(16, vh * vh / ch), ty = (vh - t) * (float)b->node->scroll_y / (ch - vh);
    RR r = { x + b->w - b->b[1] - 7, y + b->b[0] + ty + 1, 5, t - 2, { 2.5f, 2.5f, 2.5f, 2.5f }, 1 };
    fill_rr(q, &r, 0x90806A58u, clip);
}
/* one box with everything in it; ctx: it is a stacking context (with its positioned boxes) */
static void unit(P *q, Box *b, float x, float y, R clip, R aclip, int ctx)
{
    if (!stack_ok(&q->p->mem)) return;
    int far_ = !b->is_root && (x + b->ox1 < clip.x0 || x + b->ox0 > clip.x1 || y + b->oy1 < clip.y0 || y + b->oy0 > clip.y1 || none(clip));
    Stk s = { NULL, 0, 0 };
    if (ctx) {
        R in = inner_clip(b, x, y, clip);
        float ix = x, iy = y;
        origin(b, &ix, &iy);
        collect(q, b, b, ix, iy, in, b->st->pos != POS_STATIC || b->is_root ? in : aclip, &s);
        if (s.n) qsort(s.s, (size_t)s.n, sizeof(St), st_cmp);
    }
    u32 *keep = NULL;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float op = b->st->opacity;
    if (op < 1 && !q->hit) {
        if (op <= .004f) { wf(&q->p->mem, s.s); return; }
        R r = { x + b->ox0, y + b->oy0, x + b->ox1, y + b->oy1 };
        for (int i = 0; i < s.n; i++) { R t = { s.s[i].x + s.s[i].b->ox0, s.s[i].y + s.s[i].b->oy0, s.s[i].x + s.s[i].b->ox1, s.s[i].y + s.s[i].b->oy1 }; r.x0 = fmin2(r.x0, t.x0); r.y0 = fmin2(r.y0, t.y0); r.x1 = fmax2(r.x1, t.x1); r.y1 = fmax2(r.y1, t.y1); }
        if (area(q, r, clip, &x0, &y0, &x1, &y1)) { keep = wan(&q->p->mem, (size_t)(x1 - x0) * (size_t)(y1 - y0), 4); for (int j = y0; j < y1; j++) memcpy(keep + (size_t)(j - y0) * (size_t)(x1 - x0), q->cv->px + (size_t)j * (size_t)q->cv->stride + x0, (size_t)(x1 - x0) * 4); }
    }
    int k = 0;
    if (!far_) decorate(q, b, x, y, clip);
    for (; k < s.n && s.s[k].z < 0; k++) unit(q, s.s[k].b, s.s[k].x, s.s[k].y, s.s[k].clip, s.s[k].aclip, own_context(s.s[k].b));
    if (!far_) { for (int ph = 1; ph <= 3; ph++) phase(q, b, x, y, clip, aclip, ph); scrollbar(q, b, x, y, clip); }
    for (; k < s.n; k++) unit(q, s.s[k].b, s.s[k].x, s.s[k].y, s.s[k].clip, s.s[k].aclip, own_context(s.s[k].b));
    wf(&q->p->mem, s.s);
    if (keep) {
        u32 a = (u32)(op * 255 + .5f);
        for (int j = y0; j < y1; j++) { u32 *d = q->cv->px + (size_t)j * (size_t)q->cv->stride + x0, *o = keep + (size_t)(j - y0) * (size_t)(x1 - x0); for (int i = 0; i < x1 - x0; i++) d[i] = blend(o[i], d[i], a); }
        wf(&q->p->mem, keep);
    }
}
void paint_page(Page *p, web_canvas *cv, int ox, int oy)
{
    P q;
    memset(&q, 0, sizeof q);
    q.p = p; q.cv = cv; q.ox = ox; q.oy = oy; q.vw = p->vw; q.vh = p->vh;
    R all = { 0, 0, (float)p->vw, (float)p->vh };
    fill(&q, 0, 0, all.x1, all.y1, 0xFFFFFFFFu, all);
    p->anim = 0;
    if (!p->root) return;
    Node *h = doc_elem(p), *bd = doc_body(p);
    const Style *bs = h && h->st ? h->st : NULL;
    if (bs && !(bs->bg >> 24) && !bs->bgimg && !bs->grad && bd && bd->st) bs = bd->st;
    if (bs) {                                              /* the page's background covers all of it */
        RR rr = { 0, 0, all.x1, all.y1, { 0, 0, 0, 0 }, 0 };
        float zero[4] = { 0, 0, 0, 0 };
        fill_rr(&q, &rr, bs->bg, all);
        Style t = *bs;
        t.bg = 0;
        if (t.bgimg || t.grad) backdrop(&q, &t, (float)-p->sx, (float)-p->sy, p->doc_w, fmax2(p->doc_h, (float)p->vh), &rr, zero, all);
    }
    unit(&q, p->root, (float)-p->sx, (float)-p->sy, all, all, 1);
}
/* the character of block b nearest to a point; bx, by: the block's corner */
static int nearest(Page *p, Box *b, float px, float py, float bx, float by)
{
    int li = 0;
    if (!b->nln) return 0;
    for (int i = 0; i < b->nln; i++) if (py >= by + b->ln[i].y) li = i;
    Line *l = &b->ln[li];
    Frag *best = NULL;
    float bd = 1e9f;
    for (int k = l->f0; k < l->f0 + l->nf; k++) { Frag *f = &b->fr[k]; if (f->k == F_INLINE) continue; float x0 = bx + f->x, d = px < x0 ? x0 - px : px > x0 + f->w ? px - x0 - f->w : 0; if (d < bd) { bd = d; best = f; } }
    if (!best) return 0;
    float lx = px - bx - best->x;
    if (best->k == F_ATOM) return best->a + (lx > best->w / 2);
    if (best->level & 1) lx = best->w - lx;
    int i = best->a, e = best->a + best->n;
    float x = 0;
    while (i < e) { int m = i + 1 < e && b->txt[i + 1] >= 0xDC00 && b->txt[i + 1] < 0xE000 ? 2 : 1; float w = (float)text_w(p, best->st, b->txt + i, m); if (lx < x + w / 2) break; x += w; i += m; }
    return i;
}
void hit_test(Page *p, float x, float y, Hit *h)
{
    memset(h, 0, sizeof *h);
    h->blk = -1; h->at = 0;
    if (!p->root) return;
    P q;
    memset(&q, 0, sizeof q);
    q.p = p; q.hit = h; q.hx = x; q.hy = y; q.vw = p->vw; q.vh = p->vh;
    R all = { 0, 0, (float)p->vw, (float)p->vh };
    unit(&q, p->root, (float)-p->sx, (float)-p->sy, all, all, 1);
    if (h->blk <= -2) h->blk = -2 - h->blk;
    if (h->blk < 0) {                                      /* between the lines: the last block of text that begins above */
        float best = 1e9f;
        for (int i = 0; i < p->nblocks; i++) {
            float bx, by;
            Box *b = p->blocks[i];
            if (!b->nln) continue;
            box_abs_pos(b, &bx, &by);
            bx -= (float)p->sx; by -= (float)p->sy;
            float d = y < by ? (by - y) * 2 : y > by + b->h ? y - by - b->h : 0;
            d += x < bx ? bx - x : x > bx + b->w ? x - bx - b->w : 0;
            if (d < best) { best = d; h->blk = i; }
        }
    }
    if (h->blk >= 0 && h->blk < p->nblocks) { float bx, by; box_abs_pos(p->blocks[h->blk], &bx, &by); h->at = nearest(p, p->blocks[h->blk], x, y, bx - (float)p->sx, by - (float)p->sy); }
}
