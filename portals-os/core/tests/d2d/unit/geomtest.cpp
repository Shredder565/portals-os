/* geomtest.cpp - Direct2D's geometry and rasteriser (win32/d2d1/path.h, raster.h) on the build machine: areas and lengths
 * that are known, coverage against areas, both fill rules, strokes, dashes, combining, blending; then random paths. */
#include "../../../win32/d2d1/raster.h"
#include <stdio.h>
static int bad, good;
#define CHECK(c, ...) do { if (c) good++; else { bad++; printf("   FAIL %s:%d ", __FILE__ + (sizeof __FILE__ > 14 ? sizeof __FILE__ - 13 : 0), __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)
#define NEAR(v, w, tol, what) do { const double v_ = (v), w_ = (w); CHECK(fabs(v_ - w_) <= (tol), "%s: %.4f, expected %.4f", what, v_, w_); } while (0)
static const xf ID;
static double ink(const poly &q, bool winding, bool aa = true, irect c = { -20, -20, 300, 300 }) { double s = 0; scan(q, winding, aa, c, [&](int, int a, int b, const uint8_t *v) { for (int i = 0; i < b - a; i++) s += v[i]; }); return s / 255; }
static double area(const poly &a, bool wa, const poly *b = NULL, bool wb = false, int op = OP_UNION) { bands k; k.load(a, 0); if (b) k.load(*b, 1); return k.cut(wa, wb, op) ? k.area() : -1; }
static double outline_area(const poly &a, bool wa, const poly *b, bool wb, int op, int *figs = NULL, int *segs = NULL)      /* through the figures, by both rules */
{
    bands k; k.load(a, 0); if (b) k.load(*b, 1); path o;
    if (!k.cut(wa, wb, op) || !k.outline(o)) return -1;
    poly q; o.flatten(ID, 0.1f, q); const double x = ink(q, true), y = ink(q, false);
    if (figs) *figs = o.f.n;
    if (segs) *segs = o.s.n;
    CHECK(fabs(x - y) < 0.05, "an outline is filled the same by both rules: %.3f, %.3f", x, y);
    return x;
}
static uint32_t seed = 7; static float rnd(float n) { seed = seed * 1664525u + 1013904223u; return (float)(seed >> 8) / 16777216.f * n; }
int main()
{
    const double PI = 3.14159265358979;
    { path p; p.ellipse({ 100, 100 }, 60, 40); poly q; p.flatten(ID, 0.05f, q); NEAR(area(q, true), PI * 2400, 8, "ellipse area"); NEAR(ink(q, true), PI * 2400, 8, "ellipse coverage"); NEAR(ink(q, true, false), PI * 2400, 60, "ellipse, not antialiased"); const box b = p.bounds(ID); NEAR(b.l, 40, 1e-3, "left"); NEAR(b.b, 140, 1e-3, "bottom"); CHECK(inside(q, true, { 100, 100 }) && !inside(q, true, { 45, 65 }), "point in ellipse"); }
    { path p; p.rect({ 10.25f, 20.5f, 30.75f, 40.125f }); poly q; p.flatten(ID, 1, q); NEAR(ink(q, true), 20.5 * 19.625, 0.6, "a rectangle off the pixels"); }
    { path p; p.rounded({ 0, 0, 100, 50 }, 10, 10); poly q; p.flatten(ID, 0.02f, q); NEAR(area(q, true), 5000 - 400 + PI * 100, 1, "rounded rectangle"); }
    { path p; p.begin({ 0, 0 }); p.arc({ 100, 0 }, 50, 50, 0, true, false); p.end(true); NEAR(p.bounds(ID).t, -50, 0.05, "a clockwise half circle goes up"); CHECK(p.count == 1, "an arc is one segment"); poly q; p.flatten(xf{ 1, 0, 0, 1, 0, 100 }, 0.02f, q); NEAR(area(q, true), PI * 1250, 2, "half circle"); }
    { path p; p.begin({ 50, 0 }); p.arc({ 0, 50 }, 50, 50, 0, true, true); p.line({ 0, 0 }); p.end(true); poly q; p.flatten(ID, 0.02f, q); const box b = p.bounds(ID); CHECK(b.r - b.l > 99, "the large arc is wide: %.1f", b.r - b.l); }
    { /* a star: five corners, holes only by the even-odd rule */
        path p; for (int i = 0; i < 5; i++) { const double a = i * 4 * PI / 5; const v2 v = { (float)(100 + 80 * sin(a)), (float)(100 - 80 * cos(a)) }; if (i) p.line(v); else p.begin(v); } p.end(true);
        poly q; p.flatten(ID, 1, q); const double r2 = 80 * cos(2 * PI / 5) / cos(PI / 5), pent = 2.5 * r2 * r2 * sin(2 * PI / 5), star = 5 * 80 * r2 * sin(PI / 5);
        NEAR(ink(q, true), star, 5, "star, winding"); NEAR(ink(q, false), star - pent, 5, "star, even-odd"); NEAR(area(q, true), star, 0.01, "star area"); NEAR(area(q, false), star - pent, 0.01, "star area, even-odd");
        int f, s; NEAR(outline_area(q, true, NULL, false, OP_UNION, &f, &s), star, 5, "star outline"); CHECK(f == 1 && s >= 9 && s <= 11, "outline of a star: 1 figure with 10 corners, got %d, %d", f, s + 1);
        NEAR(outline_area(q, false, NULL, false, OP_UNION, &f, &s), star - pent, 5, "star outline, even-odd"); CHECK(f == 5 && s == 10, "five triangles, got %d figures, %d lines", f, s);
    }
    { path a, b; a.rect({ 10, 10, 60, 60 }); b.rect({ 40, 30, 100, 50 }); poly p, q; a.flatten(ID, 1, p); b.flatten(ID, 1, q); int f, s;
      NEAR(outline_area(p, true, &q, true, OP_UNION, &f, &s), 2500 + 1200 - 400, 0.1, "union"); CHECK(f == 1 && s == 7, "union: 8 corners, got %d figures %d", f, s + 1);
      NEAR(outline_area(p, true, &q, true, OP_INTERSECT, &f, &s), 400, 0.1, "intersection"); CHECK(f == 1 && s == 3, "a rectangle again: %d, %d", f, s); NEAR(outline_area(p, true, &q, true, OP_XOR), 2900, 0.1, "xor"); NEAR(outline_area(p, true, &q, true, OP_EXCLUDE), 2100, 0.1, "exclude"); }
    { path a, b; a.rect({ 0, 0, 50, 50 }); b.rect({ 50, 0, 90, 50 }); poly p, q; a.flatten(ID, 1, p); b.flatten(ID, 1, q); int f, s; NEAR(outline_area(p, true, &q, true, OP_UNION, &f, &s), 4500, 0.1, "neighbours"); CHECK(f == 1 && s == 3, "two rectangles that touch are one: %d, %d", f, s); NEAR(area(p, true, &q, true, OP_INTERSECT), 0, 1e-6, "they share nothing"); }
    { path a, b; a.rect({ 0, 0, 100, 100 }); b.ellipse({ 50, 50 }, 30, 30); poly p, q; a.flatten(ID, 0.02f, p); b.flatten(ID, 0.02f, q); int f; NEAR(outline_area(p, true, &q, true, OP_EXCLUDE, &f), 10000 - PI * 900, 2, "a hole"); CHECK(f == 2, "outline and hole: %d figures", f); }
    /* strokes: areas that are known */
    auto st = [](path &p, pen s, float tol = 0.02f) { poly q, *o = new poly; p.flatten(ID, tol, q); stroke(q, s, tol, *o); const double a = ink(*o, true); delete o; return a; };
    { path l; l.begin({ 20, 20 }, false); l.line({ 120, 20 }); l.end(false); pen s; s.width = 10; NEAR(st(l, s), 1000, 0.5, "line, flat"); s.start = s.end = CAP_SQUARE; NEAR(st(l, s), 1100, 0.5, "square caps"); s.start = s.end = CAP_ROUND; NEAR(st(l, s), 1000 + PI * 25, 1, "round caps"); s.start = s.end = CAP_TRIANGLE; NEAR(st(l, s), 1050, 0.5, "triangle caps");
      const float d[2] = { 2, 2 }; s = pen(); s.width = 5; s.dashes = d; s.nd = 2; NEAR(st(l, s), 250, 0.5, "dashes: half of it"); s.offset = 1; NEAR(st(l, s), 250, 0.5, "with an offset"); const float dots[2] = { 0, 2 }; s.dashes = dots; s.offset = 0; s.start = s.end = s.dash = CAP_ROUND; NEAR(st(l, s), 11 * PI * 6.25, 3, "eleven round dots"); s.dash = s.start = s.end = CAP_FLAT; NEAR(st(l, s), 0, 0.01, "flat dots are nothing"); }
    { path r; r.rect({ 50, 50, 150, 100 }); pen s; s.width = 10; NEAR(st(r, s), 110 * 60 - 90 * 40, 0.5, "rectangle, mitred"); s.join = JOIN_ROUND; NEAR(st(r, s), 110 * 60 - 90 * 40 - 100 + PI * 25, 1, "round joins"); s.join = JOIN_BEVEL; NEAR(st(r, s), 110 * 60 - 90 * 40 - 50, 0.5, "bevelled"); s.join = JOIN_MITER; s.miter = 1; NEAR(st(r, s), 110 * 60 - 90 * 40 - 100 + 100 * (sqrt(2) - 1) * 2 * 0.99999, 3, "mitre cut at the limit"); s.join = JOIN_MITER_OR_BEVEL; NEAR(st(r, s), 110 * 60 - 90 * 40 - 50, 0.5, "mitre or bevel");
      const float d[2] = { 1, 1 }; s = pen(); s.width = 10; s.dashes = d; s.nd = 2; NEAR(st(r, s), 1500, 1, "a dashed rectangle: 15 dashes"); }
    { path c; c.ellipse({ 100, 100 }, 50, 50); pen s; s.width = 8; NEAR(st(c, s), PI * (54 * 54 - 46 * 46), 4, "ring"); }
    { path l; l.begin({ 10, 10 }, false); l.line({ 60, 10 }); l.flags = PT_HIDDEN; l.line({ 60, 60 }); l.flags = 0; l.line({ 10, 60 }); l.end(false); pen s; s.width = 4; NEAR(st(l, s), 400, 0.5, "a segment that is not stroked"); }
    { path d; d.begin({ 50, 50 }, false); d.line({ 50, 50 }); d.end(false); pen s; s.width = 10; NEAR(st(d, s), 0, 0, "a dot, flat"); s.start = s.end = CAP_ROUND; NEAR(st(d, s), PI * 25, 1, "a dot, round"); }
    /* colours */
    CHECK(over(0xFF000000, 0x80800000) == 0xFF800000, "half red over black: %08x", over(0xFF000000, 0x80800000)); CHECK(scale8(0xFFFFFFFF, 255) == 0xFFFFFFFF && scale8(0xFFFFFFFF, 0) == 0 && scale8(0xFF804020, 128) == 0x80402010, "scale8: %08x", scale8(0xFF804020, 128));
    { int wrong = 0; for (uint32_t a = 0; a < 256; a++) for (uint32_t k = 0; k < 256; k++) { const uint32_t w = (a * k + 127) / 255; if (scale8(a * 0x01010101u, k) != w * 0x01010101u) wrong++; } CHECK(!wrong, "scale8 rounds as it should: %d wrong", wrong); }
    for (uint32_t a = 1; a < 256; a += 13) { const uint32_t c = a << 24 | 0x40FF10, p = premul(c), q = unpremul(p); CHECK((p >> 24) == a && abs((int)(q >> 8 & 255) - 255) <= 1, "premultiplied and back: %08x %08x %08x", c, p, q); }
    { uint32_t ramp[1024]; for (int i = 0; i < 1024; i++) ramp[i] = 0xFF000000u | (uint32_t)(i / 4); paint p; p.kind = PAINT_LINEAR; p.p0 = { 0, 0 }; p.p1 = { 100, 0 }; p.ramp = ramp; uint32_t o[300]; p.row(-50, 3, 300, o); CHECK((o[0] & 255) == 0 && (o[100] & 255) >= 127 && (o[100] & 255) <= 129 && (o[299] & 255) == 255, "linear: %u %u %u", o[0] & 255, o[100] & 255, o[299] & 255);
      p.ext = EXT_MIRROR; p.row(0, 0, 300, o); CHECK(abs((int)(o[150] & 255) - 126) < 3 && (o[199] & 255) < 3, "mirrored: %u %u", o[150] & 255, o[199] & 255); p.kind = PAINT_RADIAL; p.ext = EXT_CLAMP; p.inv = xf{ 0.01f, 0, 0, 0.01f, 0, 0 }; p.row(0, 0, 300, o); CHECK((o[0] & 255) < 3 && abs((int)(o[50] & 255) - 129) < 3 && (o[120] & 255) == 255, "radial: %u %u", o[0] & 255, o[50] & 255); }
    { uint32_t px[4] = { 0xFF000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFF000000 }, o[8]; paint p; p.kind = PAINT_IMAGE; p.im = { px, 2, 2, 2 }; p.src = { 0, 0, 2, 2 }; p.ex = p.ey = EXT_WRAP; p.row(0, 0, 8, o); CHECK(o[0] == px[0] && o[1] == px[1] && o[2] == px[0] && o[7] == px[1], "a tiled picture"); p.inv = xf{ 1, 0, 0, 1, 0.5f, 0 }; p.row(0, 0, 1, o); CHECK(abs((int)(o[0] & 255) - 128) < 2, "between two pixels: %u", o[0] & 255); }
    /* any path at all: the coverage agrees with the area of the bands, and the outline keeps it */
    int off = 0;
    for (int r = 0; r < 400; r++) {
        path p; const int nf = 1 + (int)rnd(3);
        for (int i = 0; i < nf; i++) { p.begin({ rnd(250), rnd(250) }); for (int k = 2 + (int)rnd(7); k; k--) { const v2 a = { rnd(250), rnd(250) }, b = { rnd(250), rnd(250) }, c = { rnd(250), rnd(250) }; const float w = rnd(4); if (w < 2) p.line(w < 0.3f ? v2{ floorf(a.x), p.cur().y } : a); else if (w < 3) p.curve(a, b, c); else p.arc(a, 1 + rnd(90), 1 + rnd(90), rnd(360), rnd(2) < 1, rnd(2) < 1); } p.end(rnd(2) < 1); }
        poly q; p.flatten(xf{ 1, 0, 0, 1, 0, 0 }, 0.25f, q);
        const irect all = { -1500, -1500, 1500, 1500 };
        const box bb = q.bounds(); if (bb.l < -1499 || bb.t < -1499 || bb.r > 1499 || bb.b > 1499) continue;      /* an arc of a very flat ellipse */
        for (int w = 0; w < 2; w++) { bands k; k.load(q, 0); path o; const bool ok = k.cut(w, false, OP_UNION); const double a = ink(q, w, true, all); poly z; if (!ok || !k.outline(o)) { off++; continue; } o.flatten(ID, 1, z); const double b = ink(z, false, true, all), c = ink(z, true, true, all); if (fabs(a - k.area()) > 6 || fabs(a - b) > 6 || fabs(a - c) > 6) { if (off++ < 5) printf("   path %d, rule %d: coverage %.2f, bands %.2f, outline %.2f and %.2f\n", r, w, a, k.area(), b, c); } }
        pen s; const float d[3] = { rnd(3), rnd(3), 0.5f + rnd(2) }; s.width = rnd(20); s.join = (int)rnd(4); s.start = (int)rnd(4); s.dash = (int)rnd(4); s.end = (int)rnd(4); s.miter = 1 + rnd(10); s.offset = rnd(9) - 4; if (r & 1) { s.dashes = d; s.nd = 1 + (int)rnd(3); }
        poly o; stroke(q, s, 0.25f, o); const double a = ink(o, true, true, all); CHECK(isfinite(a) && a >= 0, "stroke %d", r);
    }
    CHECK(!off, "%d of 800 random paths differ", off);
    { path p; p.begin({ NAN, 1 }); p.line({ INFINITY, -1e30f }); p.curve({ 1e20f, 0 }, { -1e20f, 5 }, { 3, 3 }); p.end(true); poly q, o; p.flatten(ID, 0.25f, q); ink(q, true); pen s; stroke(q, s, 0.25f, o); ink(o, true); bands k; k.load(q, 0); k.cut(true, true, OP_UNION); path h; h.begin({ -1e8f, -1e8f }); h.line({ 1e8f, 0 }); h.line({ 0, 1e8f }); h.end(true); poly z; h.flatten(ID, 1, z); NEAR(ink(z, true, true, { 0, 0, 10, 10 }), 100, 0.01, "a huge triangle around the window"); }
    printf("%s d2d geometry and rasteriser: %d checks, %d failed\n", bad ? "FAIL" : "PASS", good + bad, bad);
    return bad != 0;
}
