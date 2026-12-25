/*
 * path.h - the geometry behind Direct2D: paths of lines and cubic curves, flattening, strokes (caps, joins, dashes), and
 * the area arithmetic of a horizontal band sweep (outlines, combining, areas, triangles).
 * Nothing of Windows in here: tests/d2d/unit/geomtest.cpp builds it on the build machine, under the sanitizers.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "vec.h"

struct v2 { float x, y; };
static inline v2 operator+(v2 a, v2 b) { return { a.x + b.x, a.y + b.y }; }
static inline v2 operator-(v2 a, v2 b) { return { a.x - b.x, a.y - b.y }; }
static inline v2 operator*(v2 a, float k) { return { a.x * k, a.y * k }; }
static inline float dot(v2 a, v2 b) { return a.x * b.x + a.y * b.y; }
static inline float cross(v2 a, v2 b) { return a.x * b.y - a.y * b.x; }
static inline float len(v2 a) { return sqrtf(dot(a, a)); }
static inline bool same(v2 a, v2 b) { return a.x == b.x && a.y == b.y; }

struct xf {                                                  /* x' = x a + y c + e, y' = x b + y d + f: laid out like D2D1_MATRIX_3X2_F */
    float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    v2 operator()(v2 p) const { return { p.x * a + p.y * c + e, p.x * b + p.y * d + f }; }
    v2 dir(v2 p) const { return { p.x * a + p.y * c, p.x * b + p.y * d }; }
    float det() const { return a * d - b * c; }
    float scale() const { const float s = sqrtf(a * a + b * b), t = sqrtf(c * c + d * d); return s > t ? s : t; }      /* the longer side of a unit square's picture */
    bool upright() const { return (b == 0 && c == 0) || (a == 0 && d == 0); }                                         /* rectangles stay rectangles */
    xf inverse(bool *ok = NULL) const
    {
        const double k = (double)a * d - (double)b * c; xf r;
        if (ok) *ok = k != 0 && isfinite(1 / k);
        if (!(k != 0) || !isfinite(1 / k)) return r;
        r.a = (float)(d / k); r.b = (float)(-b / k); r.c = (float)(-c / k); r.d = (float)(a / k);
        r.e = (float)(((double)c * f - (double)d * e) / k); r.f = (float)(((double)b * e - (double)a * f) / k);
        return r;
    }
};
static inline xf operator*(const xf &p, const xf &q)          /* first p, then q */
{
    xf r;
    r.a = p.a * q.a + p.b * q.c; r.b = p.a * q.b + p.b * q.d; r.c = p.c * q.a + p.d * q.c; r.d = p.c * q.b + p.d * q.d;
    r.e = p.e * q.a + p.f * q.c + q.e; r.f = p.e * q.b + p.f * q.d + q.f;
    return r;
}
struct box { float l, t, r, b; bool none() const { return !(l < r && t < b); } };
static inline box meet(box a, box b) { return { a.l > b.l ? a.l : b.l, a.t > b.t ? a.t : b.t, a.r < b.r ? a.r : b.r, a.b < b.b ? a.b : b.b }; }
struct grow { box b = { INFINITY, INFINITY, -INFINITY, -INFINITY }; void at(v2 p) { if (p.x < b.l) b.l = p.x; if (p.x > b.r) b.r = p.x; if (p.y < b.t) b.t = p.y; if (p.y > b.b) b.b = p.y; } };
static inline box map_box(const xf &m, box r) { grow g; g.at(m({ r.l, r.t })); g.at(m({ r.r, r.t })); g.at(m({ r.r, r.b })); g.at(m({ r.l, r.b })); return g.b; }

/* ==== polygons: what everything becomes before it is drawn or measured ===== */
enum { PT_HIDDEN = 1, PT_ROUND = 2, PT_SMOOTH = 4 };          /* the segment that ends here is not stroked; its join is round; the point is inside a curve */
struct poly {
    struct pt { v2 p; uint8_t f; }; struct fig { int at, n; bool closed, filled; };
    vec<pt> v; vec<fig> f;
    void begin(v2 p, bool filled = true) { f.add({ v.n, 0, false, filled }); to(p); }
    void to(v2 p, int fl = 0) { if (f.n && v.add({ p, (uint8_t)fl })) f[f.n - 1].n++; }
    void end(bool closed = true) { if (f.n) f[f.n - 1].closed = closed; }
    bool bad() const { return v.oom || f.oom; }
    box bounds() const { grow g; for (int i = 0; i < v.n; i++) g.at(v[i].p); return g.b; }
};

/* ==== paths ================================================================ */
struct path {
    struct seg { uint8_t cubic, flags; v2 p[3]; };            /* a line to p[2], or a curve */
    struct fig { v2 start; int at, n; bool closed, filled; };
    vec<seg> s; vec<fig> f; bool winding = false; int count = 0; int flags = 0;   /* count: segments as the program gave them */
    bool bad() const { return s.oom || f.oom; }
    v2 cur() const { const fig &g = f[f.n - 1]; return g.n ? s[s.n - 1].p[2] : g.start; }
    void begin(v2 p, bool filled = true) { f.add({ p, s.n, 0, false, filled }); }
    void line(v2 p) { if (f.n && s.add({ 0, (uint8_t)flags, { p, p, p } })) { f[f.n - 1].n++; count++; } }
    void curve(v2 a, v2 b, v2 p) { if (f.n && s.add({ 1, (uint8_t)flags, { a, b, p } })) { f[f.n - 1].n++; count++; } }
    void quad(v2 c, v2 p) { if (!f.n) return; const v2 q = cur(); curve(q + (c - q) * (2.f / 3), p + (c - p) * (2.f / 3), p); }
    void end(bool closed) { if (f.n) f[f.n - 1].closed = closed; }
    void rect(box r) { begin({ r.l, r.t }); line({ r.r, r.t }); line({ r.r, r.b }); line({ r.l, r.b }); end(true); }
    void ellipse(v2 c, float rx, float ry)
    {
        const float k = 0.5522847498f, x = rx * k, y = ry * k;
        begin({ c.x + rx, c.y });
        curve({ c.x + rx, c.y + y }, { c.x + x, c.y + ry }, { c.x, c.y + ry }); curve({ c.x - x, c.y + ry }, { c.x - rx, c.y + y }, { c.x - rx, c.y });
        curve({ c.x - rx, c.y - y }, { c.x - x, c.y - ry }, { c.x, c.y - ry }); curve({ c.x + x, c.y - ry }, { c.x + rx, c.y - y }, { c.x + rx, c.y });
        end(true);
    }
    void rounded(box r, float rx, float ry)
    {
        const float w = (r.r - r.l) / 2, h = (r.b - r.t) / 2; rx = fabsf(rx); ry = fabsf(ry);
        if (rx > w) rx = w;
        if (ry > h) ry = h;
        if (!(rx > 0) || !(ry > 0)) { rect(r); return; }
        const float k = 1 - 0.5522847498f, x = rx * k, y = ry * k;
        begin({ r.l + rx, r.t }); line({ r.r - rx, r.t }); curve({ r.r - x, r.t }, { r.r, r.t + y }, { r.r, r.t + ry });
        line({ r.r, r.b - ry }); curve({ r.r, r.b - y }, { r.r - x, r.b }, { r.r - rx, r.b });
        line({ r.l + rx, r.b }); curve({ r.l + x, r.b }, { r.l, r.b - y }, { r.l, r.b - ry });
        line({ r.l, r.t + ry }); curve({ r.l, r.t + y }, { r.l + x, r.t }, { r.l + rx, r.t });
        end(true);
    }
    /* an elliptical arc to p, as in SVG: radii, rotation in degrees, which of the two ellipses and which way round */
    void arc(v2 p, float rx, float ry, float rot, bool clockwise, bool large)
    {
        if (!f.n) return;
        const v2 q = cur(); const int before = count;
        rx = fabsf(rx); ry = fabsf(ry);
        if (same(p, q)) return;
        if (!(rx > 0) || !(ry > 0) || !isfinite(rx + ry + rot)) { line(p); return; }
        const double th = rot * 3.14159265358979323846 / 180, co = cos(th), si = sin(th), dx = ((double)q.x - p.x) / 2, dy = ((double)q.y - p.y) / 2;
        const double x1 = co * dx + si * dy, y1 = -si * dx + co * dy; double RX = rx, RY = ry;
        const double l = x1 * x1 / (RX * RX) + y1 * y1 / (RY * RY); if (l > 1) { RX *= sqrt(l); RY *= sqrt(l); }                    /* too small to reach: blown up */
        double k = (RX * RX * RY * RY - RX * RX * y1 * y1 - RY * RY * x1 * x1) / (RX * RX * y1 * y1 + RY * RY * x1 * x1); k = sqrt(k > 0 ? k : 0); if (large == clockwise) k = -k;
        const double cx = k * RX * y1 / RY, cy = -k * RY * x1 / RX, a0 = atan2((y1 - cy) / RY, (x1 - cx) / RX), a1 = atan2((-y1 - cy) / RY, (-x1 - cx) / RX), mx = ((double)q.x + p.x) / 2, my = ((double)q.y + p.y) / 2;
        double sweep = a1 - a0; const double pi2 = 6.28318530717958647693;
        if (clockwise && sweep < 0) sweep += pi2; else if (!clockwise && sweep > 0) sweep -= pi2;
        const int n = (int)ceil(fabs(sweep) / 1.5707963267948966 - 1e-9); const double st = sweep / (n ? n : 1), h = 4.0 / 3 * tan(st / 4);
        for (int i = 0; i < n; i++) {
            const double a = a0 + st * i, b = a + st, ca = cos(a), sa = sin(a), cb = cos(b), sb = sin(b); const double u[6] = { ca - h * sa, sa + h * ca, cb + h * sb, sb - h * cb, cb, sb }; v2 o[3];
            for (int j = 0; j < 3; j++) { const double X = u[2 * j] * RX + cx, Y = u[2 * j + 1] * RY + cy; o[j] = { (float)(co * X - si * Y + mx), (float)(si * X + co * Y + my) }; }
            curve(o[0], o[1], i == n - 1 ? p : o[2]);
        }
        if (count > before) count = before + 1;               /* one segment to the program */
    }
    void put(const path &o, const xf &m)                        /* o's figures, transformed */
    {
        const int base = s.n;
        for (int i = 0; i < o.s.n; i++) { seg q = o.s[i]; for (v2 &x : q.p) x = m(x); s.add(q); }
        for (int i = 0; i < o.f.n; i++) { fig g = o.f[i]; g.start = m(g.start); g.at += base; f.add(g); }
        count += o.count;
    }
    static int steps(v2 a, v2 b, v2 c, v2 d, float tol)
    {
        const float p = len(a - b * 2 + c), q = len(b - c * 2 + d), k = sqrtf(0.75f * (p > q ? p : q) / tol);
        return k < 1 ? 1 : k < 500 ? (int)ceilf(k) : 500;    /* also when k is not a number */
    }
    static v2 on(v2 a, v2 b, v2 c, v2 d, float t) { const float u = 1 - t; return a * (u * u * u) + b * (3 * u * u * t) + c * (3 * u * t * t) + d * (t * t * t); }
    /* every curve as lines that stay within tol of it, after the transformation */
    void flatten(const xf &m, float tol, poly &o) const
    {
        if (!(tol > 1e-4f)) tol = 1e-4f;
        for (int i = 0; i < f.n; i++) {
            v2 c = m(f[i].start);
            o.begin(c, f[i].filled);
            for (int j = 0; j < f[i].n; j++) {
                const seg &g = s[f[i].at + j]; const v2 e = m(g.p[2]);
                if (g.cubic) { const v2 a = m(g.p[0]), b = m(g.p[1]); const int n = steps(c, a, b, e, tol); for (int k = 1; k < n; k++) o.to(on(c, a, b, e, (float)k / (float)n), g.flags | PT_SMOOTH); }
                o.to(e, g.flags); c = e;
            }
            o.end(f[i].closed);
        }
    }
    box bounds(const xf &m) const                               /* exact: with the turning points of the curves */
    {
        grow g;
        for (int i = 0; i < f.n; i++) {
            v2 c = m(f[i].start);
            g.at(c);
            for (int j = 0; j < f[i].n; j++) {
                const seg &q = s[f[i].at + j]; const v2 e = m(q.p[2]);
                g.at(e);
                if (q.cubic) {
                    const v2 a = m(q.p[0]), b = m(q.p[1]);
                    for (int ax = 0; ax < 2; ax++) {
                        const double p0 = ax ? c.y : c.x, p1 = ax ? a.y : a.x, p2 = ax ? b.y : b.x, p3 = ax ? e.y : e.x, A = p3 - 3 * p2 + 3 * p1 - p0, B = 2 * (p2 - 2 * p1 + p0), C = p1 - p0, D = B * B - 4 * A * C;
                        double t[2] = { -1, -1 };
                        if (fabs(A) < 1e-9 * (fabs(B) + fabs(C))) t[0] = B != 0 ? -C / B : -1; else if (D >= 0) { t[0] = (-B + sqrt(D)) / (2 * A); t[1] = (-B - sqrt(D)) / (2 * A); }
                        for (double u : t) if (u > 0 && u < 1) g.at(on(c, a, b, e, (float)u));
                    }
                }
                c = e;
            }
        }
        return g.b;
    }
};

/* ==== inside? ============================================================== */
static bool inside(const poly &q, bool winding, v2 p)
{
    int w = 0;
    for (int i = 0; i < q.f.n; i++) {
        const poly::fig &f = q.f[i];
        if (!f.filled) continue;
        for (int j = 0; j < f.n; j++) {
            const v2 a = q.v[f.at + j].p, b = q.v[f.at + (j + 1 < f.n ? j + 1 : 0)].p;
            if ((a.y <= p.y) == (b.y <= p.y)) continue;
            const double x = a.x + ((double)p.y - a.y) * ((double)b.x - a.x) / ((double)b.y - a.y);
            if (p.x < x) w += b.y > a.y ? 1 : -1;
        }
    }
    return winding ? w != 0 : w & 1;
}

/* ==== strokes ============================================================== */
enum { CAP_FLAT, CAP_SQUARE, CAP_ROUND, CAP_TRIANGLE };       /* the numbers of D2D1_CAP_STYLE and D2D1_LINE_JOIN */
enum { JOIN_MITER, JOIN_BEVEL, JOIN_ROUND, JOIN_MITER_OR_BEVEL };
struct pen { float width = 1; int start = CAP_FLAT, end = CAP_FLAT, dash = CAP_FLAT, join = JOIN_MITER; float miter = 10, offset = 0; const float *dashes = NULL; int nd = 0; };      /* dashes and offset in widths */

/* A stroke is the union of simple pieces (a rectangle for each segment, a wedge for each join, the caps), all turning the
 * same way, to be filled by the non-zero rule: no case where an offset curve would fold over itself. */
struct stroker {
    poly &o; const pen &s; float h, tol;
    stroker(poly &q, const pen &z, float t) : o(q), s(z), h(fabsf(z.width) / 2), tol(t) {}
    v2 b[260]; int n = 0;
    void put(v2 p) { if (n < 260) b[n++] = p; }
    void emit()
    {
        double a = 0;
        for (int i = 0; i < n; i++) { const v2 p = b[i], q = b[i + 1 < n ? i + 1 : 0]; a += (double)p.x * q.y - (double)p.y * q.x; }
        if (n > 2 && a != 0) { o.begin(b[a > 0 ? 0 : n - 1]); for (int i = 1; i < n; i++) o.to(b[a > 0 ? i : n - 1 - i]); o.end(); }
        n = 0;
    }
    void fan(v2 c, v2 u, v2 w, bool half)                    /* c + u h round to c + w h; half: through the side u turned right by 90 degrees */
    {
        float a = half ? -3.14159265f : atan2f(cross(u, w), dot(u, w)); const float st = 2 * acosf(h > tol ? 1 - tol / h : 0); int k = (int)ceilf(fabsf(a) / (st > 0.03f ? st : 0.03f)); if (k < 1) k = 1; if (k > 250) k = 250;
        put(c); put(c + u * h);
        for (int i = 1; i < k; i++) { const float t = a * (float)i / (float)k, co = cosf(t), si = sinf(t); put(c + v2{ u.x * co - u.y * si, u.x * si + u.y * co } * h); }
        put(c + w * h); emit();
    }
    void cap(v2 p, v2 d, int kind)                            /* d: out of the line */
    {
        const v2 nn = { -d.y, d.x };
        if (kind == CAP_SQUARE) { put(p + nn * h); put(p + (nn + d) * h); put(p + (d - nn) * h); put(p - nn * h); emit(); }
        else if (kind == CAP_ROUND) fan(p, nn, nn * -1, true);
        else if (kind == CAP_TRIANGLE) { put(p + nn * h); put(p + d * h); put(p - nn * h); emit(); }
    }
    void join(v2 p, v2 d1, v2 d2, int fl)
    {
        const float c = cross(d1, d2), k = dot(d1, d2);
        if (fabsf(c) < 1e-7f && k > 0) return;
        const float side = c > 0 ? -1.f : 1.f; const v2 u = v2{ -d1.y, d1.x } * side, w = v2{ -d2.y, d2.x } * side;          /* on the outer side */
        int kind = fl & PT_ROUND ? JOIN_ROUND : s.join;
        if (fl & PT_SMOOTH && kind != JOIN_ROUND) kind = JOIN_BEVEL;
        if (kind == JOIN_ROUND) { if (k < -0.99999f) fan(p, u, u * -1, true); else fan(p, u, w, false); if (k < -0.99999f) cap(p, d1, CAP_ROUND); return; }
        put(p); put(p + u * h);
        if (kind != JOIN_BEVEL) {
            const float lim = s.miter > 1 ? s.miter : 1; v2 m = u + w; const float ml = len(m), cs = ml / 2;                   /* cos of half the turn: the tip is h / cs away */
            if (ml > 1e-4f && 1 / cs <= lim) put(p + m * (h / (ml * cs)));
            else if (kind == JOIN_MITER) {                    /* too long: cut off where the limit is */
                m = ml > 1e-4f ? m * (1 / ml) : d1; const float si = sqrtf(cs < 1 ? 1 - cs * cs : 0), e = si > 1e-4f ? (lim - cs) / si : 0;
                put(p + (u + d1 * e) * h); put(p + (w - d2 * e) * h);
            }
        }
        put(p + w * h); emit();
    }
    void run(const poly::pt *v, int k, bool closed, int c0, int c1, v2 dflt)      /* neighbours differ; a single point is a dot */
    {
        if (k < 2) { if (k) { cap(v[0].p, dflt * -1, c0); cap(v[0].p, dflt, c1); } return; }
        const int m = closed ? k : k - 1; v2 first = { 0, 0 }, last = first;
        for (int i = 0; i < m; i++) {
            const v2 a = v[i].p, c = v[i + 1 < k ? i + 1 : 0].p; v2 d = c - a; const float l = len(d);
            if (!(l > 0)) continue;
            d = d * (1 / l); const v2 nn = v2{ -d.y, d.x } * h;
            put(a + nn); put(c + nn); put(c - nn); put(a - nn); emit();
            if (i) join(a, last, d, v[i].f); else first = d;
            last = d;
        }
        if (closed) join(v[0].p, last, first, v[0].f); else { cap(v[0].p, first * -1, c0); cap(v[k - 1].p, last, c1); }
    }
    void dashed(const poly::pt *v, int k, bool closed)
    {
        vec<float> ds; float sum = 0; for (int r = 0; r < (s.nd & 1 ? 2 : 1); r++) for (int i = 0; i < s.nd; i++) { const float x = fabsf(s.dashes[i]) * h * 2; ds.add(x); sum += x; }
        float total = 0; for (int i = 0; i < (closed ? k : k - 1); i++) total += len(v[i + 1 < k ? i + 1 : 0].p - v[i].p);
        if (!(sum > 0) || !isfinite(sum) || ds.oom || !(total / sum * (float)ds.n < 200000)) { run(v, k, closed, s.start, s.end, { 1, 0 }); return; }
        float at = fmodf(s.offset * h * 2, sum); if (at < 0) at += sum;
        int di = 0; while (at >= ds[di] && (at > 0 || ds[di] == 0)) { if (ds[di] == 0 && at == 0 && !(di & 1)) break; at -= ds[di]; di = (di + 1) % ds.n; }
        float left = ds[di] - at; bool on = !(di & 1), at_start = true; const bool began = on;
        vec<poly::pt> cur, first; v2 d = { 1, 0 };
        if (on) cur.add(v[0]);
        for (int i = 0; i < (closed ? k : k - 1); i++) {
            v2 a = v[i].p; const poly::pt &e = v[i + 1 < k ? i + 1 : 0]; float l = len(e.p - a);
            if (!(l > 0)) continue;
            d = (e.p - a) * (1 / l);
            while (left <= l) {
                a = a + d * left; l -= left;
                if (on) {
                    if (!cur.n || !same(cur[cur.n - 1].p, a)) cur.add({ a, 0 });
                    if (at_start && closed && began) first.all(cur); else run(cur.p, cur.n, false, at_start ? s.start : s.dash, s.dash, d);
                    cur.n = 0; at_start = false;
                } else { cur.n = 0; cur.add({ a, 0 }); at_start = false; }
                on = !on; di = (di + 1) % ds.n; left = ds[di];
                if (left == 0 && l == 0) break;
            }
            left -= l;
            if (on && l > 0) cur.add(e);
        }
        if (on && cur.n) {
            if (closed && first.n) { for (int i = same(cur[cur.n - 1].p, first[0].p); i < first.n; i++) cur.add(first[i]); first.n = 0; run(cur.p, cur.n, false, s.dash, s.dash, d); }
            else if (closed && at_start) run(v, k, true, 0, 0, d);
            else run(cur.p, cur.n, false, at_start ? s.start : s.dash, s.end, d);
        }
        if (first.n) run(first.p, first.n, false, s.dash, s.dash, d);
    }
    void figure(const poly::pt *v, int k, bool closed)
    {
        vec<poly::pt> c; bool hid = false;
        for (int i = 0; i < k; i++) { if (!isfinite(v[i].p.x + v[i].p.y)) return; if (i && v[i].f & PT_HIDDEN) hid = true; if (!c.n || !same(c[c.n - 1].p, v[i].p)) c.add(v[i]); else c[c.n - 1].f |= v[i].f & ~PT_SMOOTH; }
        if (closed && c.n > 1 && same(c[0].p, c[c.n - 1].p)) { c[0].f = c[c.n - 1].f & ~PT_SMOOTH; c.n--; }
        if (c.oom || !c.n) return;
        if (c.n == 1) closed = false;
        if (!hid) { if (s.nd && c.n > 1) dashed(c.p, c.n, closed); else run(c.p, c.n, closed, s.start, s.end, { 1, 0 }); return; }
        for (int i = 0; i + 1 < c.n; ) {                      /* only the visible stretches */
            if (c[i + 1].f & PT_HIDDEN) { i++; continue; }
            int j = i + 1; while (j + 1 < c.n && !(c[j + 1].f & PT_HIDDEN)) j++;
            if (s.nd) dashed(c.p + i, j - i + 1, false); else run(c.p + i, j - i + 1, false, i ? CAP_FLAT : s.start, j + 1 < c.n || closed ? CAP_FLAT : s.end, { 1, 0 });
            i = j;
        }
        if (closed) { const poly::pt e[2] = { c[c.n - 1], c[0] }; run(e, 2, false, CAP_FLAT, CAP_FLAT, { 1, 0 }); }
    }
};
static void stroke(const poly &q, const pen &s, float tol, poly &o)
{
    if (!(fabsf(s.width) > 0) || !isfinite(s.width)) return;
    stroker k(o, s, tol);
    for (int i = 0; i < q.f.n; i++) k.figure(q.v.p + q.f[i].at, q.f[i].n, q.f[i].closed);
}

/* ==== areas ================================================================
 * The plane is cut into bands at every corner and crossing. Inside a band the edges do not cross, so what is inside is a
 * row of trapezoids; op(in a, in b) says what counts. */
enum { OP_UNION, OP_INTERSECT, OP_XOR, OP_EXCLUDE };          /* the numbers of D2D1_COMBINE_MODE */
struct bands {
    struct edge { double x0, y0, x1, y1; int dir, who; double at(double y) const { return y <= y0 ? x0 : y >= y1 ? x1 : x0 + (y - y0) * (x1 - x0) / (y1 - y0); } };
    struct trap { double l0, r0, l1, r1; int y; };             /* between ys[y] and ys[y + 1] */
    vec<edge> e; vec<double> ys; vec<trap> t; double eps = 1e-9; bool ok = true;
    void load(const poly &q, int who)
    {
        for (int i = 0; i < q.f.n; i++) if (q.f[i].filled) for (int j = 0; j < q.f[i].n; j++) {
            const v2 a = q.v[q.f[i].at + j].p, b = q.v[q.f[i].at + (j + 1 < q.f[i].n ? j + 1 : 0)].p;
            if (!isfinite(a.x + a.y + b.x + b.y)) { ok = false; return; }
            const double m = fmax(fmax(fabs(a.x), fabs(a.y)), fmax(fabs(b.x), fabs(b.y))) * 1e-9; if (m > eps) eps = m;
            if (a.y < b.y) e.add({ a.x, a.y, b.x, b.y, 1, who }); else if (b.y < a.y) e.add({ b.x, b.y, a.x, a.y, -1, who });
        }
    }
    double snap(double y) const { int lo = 0, hi = ys.n; while (hi - lo > 1) { const int m = (lo + hi) / 2; if (ys[m] <= y + eps / 2) lo = m; else hi = m; } return lo + 1 < ys.n && fabs(ys[lo + 1] - y) < fabs(ys[lo] - y) ? ys[lo + 1] : ys[lo]; }
    bool cut(bool wa, bool wb, int op)
    {
        sort_it(e.p, e.n, [](const edge &a, const edge &b) { return a.y0 < b.y0; });
        for (int i = 0; i < e.n; i++) { ys.add(e[i].y0); ys.add(e[i].y1); }
        for (int i = 0; i < e.n && ok; i++) for (int j = i + 1; j < e.n && e[j].y0 < e[i].y1; j++) {
            const edge &a = e[i], &b = e[j]; const double y0 = b.y0, y1 = a.y1 < b.y1 ? a.y1 : b.y1, d0 = a.at(y0) - b.at(y0), d1 = a.at(y1) - b.at(y1);
            if ((d0 < 0 && d1 > 0) || (d0 > 0 && d1 < 0)) { if (!ys.add(y0 + (y1 - y0) * d0 / (d0 - d1)) || ys.n > 4000000) ok = false; }
        }
        if (!ok || e.oom || ys.oom) return ok = false;
        sort_it(ys.p, ys.n, [](double a, double b) { return a < b; });
        int k = 0; for (int i = 0; i < ys.n; i++) if (!k || ys[i] > ys[k - 1] + eps) ys[k++] = ys[i];
        ys.n = k;
        for (int i = 0; i < e.n; i++) { e[i].y0 = snap(e[i].y0); e[i].y1 = snap(e[i].y1); }
        struct act { double x; int i; }; vec<act> a; int next = 0;
        sort_it(e.p, e.n, [](const edge &p, const edge &q) { return p.y0 < q.y0; });
        for (int y = 0; y + 1 < ys.n; y++) {
            const double y0 = ys[y], y1 = ys[y + 1], mid = (y0 + y1) / 2;
            int m = 0; for (int i = 0; i < a.n; i++) if (e[a[i].i].y1 > y0) a[m++] = a[i];
            a.n = m;
            for (; next < e.n && e[next].y0 <= y0; next++) if (e[next].y1 > y0) a.add({ 0, next });
            for (int i = 0; i < a.n; i++) { a[i].x = e[a[i].i].at(mid); const act z = a[i]; int j = i; for (; j && a[j - 1].x > z.x; j--) a[j] = a[j - 1]; a[j] = z; }
            int w[2] = { 0, 0 }, open = -1; const int from = t.n;
            for (int i = 0; i < a.n; i++) {
                const edge &g = e[a[i].i]; w[g.who] += g.dir;
                const bool A = wa ? w[0] != 0 : w[0] & 1, B = wb ? w[1] != 0 : w[1] & 1, in = op == OP_UNION ? A || B : op == OP_INTERSECT ? A && B : op == OP_XOR ? A != B : A && !B;
                if (in == (open >= 0)) continue;
                if (in) {                                     /* where one ends the next begins: one piece */
                    if (t.n > from && fabs(e[a[i].i].at(y0) - t[t.n - 1].r0) <= eps && fabs(e[a[i].i].at(y1) - t[t.n - 1].r1) <= eps) { t.n--; keep0 = t[t.n].l0; keep1 = t[t.n].l1; open = i; continue; }
                    open = i; keep0 = g.at(y0); keep1 = g.at(y1);
                } else { const trap z = { keep0, g.at(y0), keep1, g.at(y1), y }; if (z.r0 - z.l0 > eps || z.r1 - z.l1 > eps) t.add(z); open = -1; }
            }
        }
        return ok = !(a.oom || t.oom);
    }
    double keep0 = 0, keep1 = 0;
    double area() const { double s = 0; for (int i = 0; i < t.n; i++) s += (t[i].r0 - t[i].l0 + t[i].r1 - t[i].l1) / 2 * (ys[t[i].y + 1] - ys[t[i].y]); return s; }

    /* the border of the trapezoids as closed figures (filled by either rule) */
    bool outline(path &o)
    {
        struct node { double x; int y; }; struct dedge { int a, b; bool used; };
        vec<node> nd; vec<dedge> d; vec<int> lv; const double tie = eps * 64;
        int ta = 0;                                           /* trapezoids are in the order of their bands */
        vec<double> xs; vec<int> t0, t1; t0.room(t.n + 1); t1.room(t.n + 1); if (t0.oom || t1.oom) return false; t0.n = t1.n = t.n;
        for (int y = 0; y < ys.n; y++) {
            int pa = ta, na = pa; while (pa > 0 && t[pa - 1].y == y - 1) pa--;
            while (na < t.n && t[na].y == y) na++;
            xs.n = 0;
            for (int i = pa; i < ta; i++) { xs.add(t[i].l1); xs.add(t[i].r1); }
            for (int i = ta; i < na; i++) { xs.add(t[i].l0); xs.add(t[i].r0); }
            sort_it(xs.p, xs.n, [](double a, double b) { return a < b; });
            const int base = nd.n;
            for (int i = 0; i < xs.n; i++) if (nd.n == base || xs[i] > nd[nd.n - 1].x + tie) nd.add({ xs[i], y });
            if (nd.oom || xs.oom) return false;
            auto id = [&](double x) { int lo = base, hi = nd.n; while (hi - lo > 1) { const int m = (lo + hi) / 2; if (nd[m].x <= x) lo = m; else hi = m; } return lo; };
            const int cnt = nd.n - base; lv.n = 0; for (int i = 0; i < cnt; i++) lv.add(0);
            for (int i = pa; i < ta; i++) { const int a = id(t[i].l1), b = id(t[i].r1); for (int k = a; k < b; k++) lv[k - base]--; d.add({ a, t0[i], false }); d.add({ t1[i], b, false }); }
            for (int i = ta; i < na; i++) { const int a = id(t[i].l0), b = id(t[i].r0); for (int k = a; k < b; k++) lv[k - base]++; t0[i] = a; t1[i] = b; }
            for (int k = 0; k + 1 < cnt; k++) if (lv[k] > 0) d.add({ base + k, base + k + 1, false }); else if (lv[k] < 0) d.add({ base + k + 1, base + k, false });
            ta = na;
        }
        if (d.oom || lv.oom) return false;
        sort_it(d.p, d.n, [](const dedge &a, const dedge &b) { return a.a < b.a; });
        vec<int> at; for (int i = 0, k = 0; i <= nd.n; i++) { while (k < d.n && d[k].a < i) k++; at.add(k); }
        if (at.oom) return false;
        o.winding = true;
        vec<v2> lp;
        for (int i = 0; i < d.n; i++) {
            if (d[i].used) continue;
            lp.n = 0; int c = i;
            for (;;) {
                d[c].used = true; const node &q = nd[d[c].a], &z = nd[d[c].b]; lp.add({ (float)q.x, (float)ys[q.y] });
                const double dx = z.x - q.x, dy = ys[z.y] - ys[q.y]; int best = -1; double ba = 1e9;
                for (int k = at[d[c].b]; k < at[d[c].b + 1]; k++) if (!d[k].used) {                 /* the sharpest right turn: figures that touch stay apart */
                    const node &w = nd[d[k].b]; const double ex = w.x - z.x, ey = ys[w.y] - ys[z.y], an = -atan2(dx * ey - dy * ex, dx * ex + dy * ey);
                    if (an < ba) { ba = an; best = k; }
                }
                if (best < 0 || d[i].a == d[c].b) break;
                c = best;
            }
            for (int pass = 0; pass < 2; pass++) {               /* corners that are none */
                int m = 0;
                for (int k = 0; k < lp.n; k++) {
                    const v2 p = m ? lp[m - 1] : lp[lp.n - 1], q = lp[k], z = lp[k + 1 < lp.n ? k + 1 : 0], u = q - p, w = z - q;
                    if (same(p, q) || same(q, z) || (fabsf(cross(u, w)) <= 2e-5f * len(u) * len(w) && dot(u, w) > 0)) continue;
                    lp[m++] = q;
                }
                lp.n = m;
            }
            if (lp.n < 3) continue;
            o.begin(lp[0]); for (int k = 1; k < lp.n; k++) o.line(lp[k]);
            o.end(true);
        }
        return !o.bad() && !lp.oom;
    }
};
