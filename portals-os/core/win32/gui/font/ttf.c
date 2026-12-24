/*
 * ttf.c - Portals' TrueType reader and anti-aliased rasteriser. See ttf.h.
 *
 * Include it from one C file after defining TTF_ALLOC(n) and TTF_FREE(p)
 * (and having memset/memcpy declared): the kernel's font.c and the host
 * unit test (tests/gui/font/ttftest.c) both do. Every read of the font
 * file is bounds-checked: a damaged font gives empty glyphs, never a fault.
 */
#include "ttf.h"

#ifndef TTF_ALLOC
#error "define TTF_ALLOC and TTF_FREE before including ttf.c"
#endif

typedef unsigned char  tu8;
typedef unsigned short tu16;
typedef unsigned int   tu32;

/* ---- big-endian reads, bounds-checked --------------------------------- */
static tu32 t_u8(const ttf_face *f, tu32 o) { return o < f->size ? f->data[o] : 0; }
static tu32 t_u16(const ttf_face *f, tu32 o) { return (o + 2 <= f->size && o + 2 > o) ? (tu32)(f->data[o] << 8 | f->data[o + 1]) : 0; }
static int  t_s16(const ttf_face *f, tu32 o) { return (short)t_u16(f, o); }
static tu32 t_u32(const ttf_face *f, tu32 o)
{
    if (o + 4 > f->size || o + 4 < o) return 0;
    const tu8 *p = f->data + o;
    return (tu32)p[0] << 24 | (tu32)p[1] << 16 | (tu32)p[2] << 8 | p[3];
}

static float t_floor(float v) { int i = (int)v; return (float)(v < (float)i ? i - 1 : i); }
static float t_ceil(float v) { int i = (int)v; return (float)(v > (float)i ? i + 1 : i); }
static float t_abs(float v) { return v < 0 ? -v : v; }

static tu32 find_table(const ttf_face *f, tu32 dir, const char *tag, tu32 *len)
{
    tu32 n = t_u16(f, dir + 4);
    for (tu32 i = 0; i < n; i++) {
        tu32 r = dir + 12 + 16 * i;
        if (r + 16 > f->size) break;
        if (!memcmp(f->data + r, tag, 4)) {
            tu32 off = t_u32(f, r + 8), l = t_u32(f, r + 12);
            if (off >= f->size || l > f->size - off) return 0;
            if (len) *len = l;
            return off;
        }
    }
    return 0;
}

int ttf_face_count(const unsigned char *data, unsigned int size)
{
    ttf_face f; f.data = data; f.size = size;
    if (size >= 12 && !memcmp(data, "ttcf", 4)) return (int)t_u32(&f, 8);
    return size >= 12 ? 1 : 0;
}

/* a name table string (platform 3: UTF-16BE; platform 1: Mac Roman, ASCII part) as UTF-8 */
static void read_name(const ttf_face *f, tu32 name, int id, char *out, int max)
{
    out[0] = 0;
    if (!name) return;
    tu32 count = t_u16(f, name + 2), strs = name + t_u16(f, name + 4);
    int best = -1, best_score = 0;
    for (tu32 i = 0; i < count; i++) {
        tu32 r = name + 6 + 12 * i;
        if ((int)t_u16(f, r + 6) != id) continue;
        tu32 plat = t_u16(f, r), enc = t_u16(f, r + 2), lang = t_u16(f, r + 4);
        int score = 0;
        if (plat == 3 && (enc == 1 || enc == 10)) score = lang == 0x409 ? 4 : 3;
        else if (plat == 0) score = 2;
        else if (plat == 1 && enc == 0) score = 1;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) return;
    tu32 r = name + 6 + 12 * (tu32)best, plat = t_u16(f, r), len = t_u16(f, r + 8), off = strs + t_u16(f, r + 10);
    int k = 0;
    if (plat == 1) {
        for (tu32 i = 0; i < len && k < max - 1; i++) { tu32 c = t_u8(f, off + i); out[k++] = (char)(c < 128 ? c : '?'); }
    } else {
        for (tu32 i = 0; i + 1 < len; i += 2) {
            tu32 c = t_u16(f, off + i);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) { tu32 lo = t_u16(f, off + i + 2); c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
            if (c < 0x80) { if (k + 1 >= max) break; out[k++] = (char)c; }
            else if (c < 0x800) { if (k + 2 >= max) break; out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
            else if (c < 0x10000) { if (k + 3 >= max) break; out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
            else { if (k + 4 >= max) break; out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | ((c >> 12) & 63)); out[k++] = (char)(0x80 | ((c >> 6) & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        }
    }
    out[k] = 0;
}

int ttf_load(ttf_face *f, const unsigned char *data, unsigned int size, int index)
{
    memset(f, 0, sizeof *f);
    f->data = data; f->size = size;
    if (size < 12) return -1;
    tu32 dir = 0;
    if (!memcmp(data, "ttcf", 4)) {
        if (index < 0 || (tu32)index >= t_u32(f, 8)) return -1;
        dir = t_u32(f, 12 + 4 * (tu32)index);
    }
    tu32 ver = t_u32(f, dir);
    if (ver != 0x00010000 && ver != 0x74727565) return -2;       /* 'OTTO' (CFF) is not supported */
    tu32 head = find_table(f, dir, "head", 0), hhea = find_table(f, dir, "hhea", 0), maxp = find_table(f, dir, "maxp", 0);
    tu32 cmap = find_table(f, dir, "cmap", 0), os2 = find_table(f, dir, "OS/2", 0), post = find_table(f, dir, "post", 0);
    tu32 name = find_table(f, dir, "name", 0), loclen = 0;
    f->glyf = find_table(f, dir, "glyf", 0);
    f->loca = find_table(f, dir, "loca", &loclen);
    f->hmtx = find_table(f, dir, "hmtx", 0);
    f->kern = find_table(f, dir, "kern", 0);
    f->gsub = find_table(f, dir, "GSUB", 0); f->gpos = find_table(f, dir, "GPOS", 0); f->gdef = find_table(f, dir, "GDEF", 0);
    if (!head || !hhea || !maxp || !cmap || !f->glyf || !f->loca || !f->hmtx) return -3;
    f->upem = (int)t_u16(f, head + 18);
    if (f->upem < 16 || f->upem > 16384) return -4;
    f->xmin = t_s16(f, head + 36); f->ymin = t_s16(f, head + 38);
    f->xmax = t_s16(f, head + 40); f->ymax = t_s16(f, head + 42);
    f->mac_style = (int)t_u16(f, head + 44);
    f->loca_long = t_s16(f, head + 50) != 0;
    f->num_glyphs = (int)t_u16(f, maxp + 4);
    if ((tu32)(f->num_glyphs + 1) * (f->loca_long ? 4u : 2u) > loclen) f->num_glyphs = (int)(loclen / (f->loca_long ? 4u : 2u)) - 1;
    f->ascender = t_s16(f, hhea + 4); f->descender = t_s16(f, hhea + 6); f->line_gap = t_s16(f, hhea + 8);
    f->max_adv = (int)t_u16(f, hhea + 10);
    f->num_hmetrics = (int)t_u16(f, hhea + 34);
    if (f->num_hmetrics < 1) return -5;
    f->win_ascent = f->ascender; f->win_descent = -f->descender;
    f->typo_ascender = f->ascender; f->typo_descender = f->descender; f->typo_line_gap = f->line_gap;
    f->weight = (f->mac_style & 1) ? 700 : 400;
    if (os2) {
        tu32 v = t_u16(f, os2);
        f->x_avg_char_width = t_s16(f, os2 + 2);
        f->weight = (int)t_u16(f, os2 + 4);
        f->panose_proportion = (int)t_u8(f, os2 + 35);
        f->fs_selection = (int)t_u16(f, os2 + 62);
        f->typo_ascender = t_s16(f, os2 + 68); f->typo_descender = t_s16(f, os2 + 70); f->typo_line_gap = t_s16(f, os2 + 72);
        f->win_ascent = (int)t_u16(f, os2 + 74); f->win_descent = (int)t_u16(f, os2 + 76);
        if (v >= 2) { f->x_height = t_s16(f, os2 + 86); f->cap_height = t_s16(f, os2 + 88); }
    }
    if (post) {
        f->underline_pos = t_s16(f, post + 8); f->underline_thick = t_s16(f, post + 10);
        f->is_fixed_pitch = t_u32(f, post + 12) != 0;
    }
    if (!f->underline_thick) { f->underline_thick = f->upem / 14; f->underline_pos = -f->upem / 10; }
    /* cmap: Windows full Unicode (format 12), Unicode platform, then the BMP (format 4) */
    tu32 nsub = t_u16(f, cmap + 2);
    int best = 0;
    for (tu32 i = 0; i < nsub; i++) {
        tu32 r = cmap + 4 + 8 * i, plat = t_u16(f, r), enc = t_u16(f, r + 2), off = cmap + t_u32(f, r + 4);
        tu32 fmt = t_u16(f, off);
        int score = 0;
        if (fmt == 12 && (plat == 3 && enc == 10)) score = 6;
        else if (fmt == 12 && plat == 0) score = 5;
        else if (fmt == 4 && plat == 3 && enc == 1) score = 4;
        else if (fmt == 4 && plat == 0) score = 3;
        else if (fmt == 4 && plat == 3 && enc == 0) score = 2;          /* symbol fonts */
        if (score > best) { best = score; f->cmap_sub = off; f->cmap_format = (int)fmt; }
    }
    if (!best) return -6;
    if (f->x_avg_char_width <= 0) { int a, l; ttf_hmetrics(f, ttf_glyph(f, 'x'), &a, &l); f->x_avg_char_width = a; }
    read_name(f, name, 1, f->family, sizeof f->family);
    read_name(f, name, 2, f->style, sizeof f->style);
    read_name(f, name, 4, f->full, sizeof f->full);
    return 0;
}

unsigned int ttf_glyph(const ttf_face *f, unsigned int cp)
{
    tu32 t = f->cmap_sub;
    if (!t) return 0;
    if (f->cmap_format == 12) {
        tu32 n = t_u32(f, t + 12), lo = 0, hi = n;
        while (lo < hi) {
            tu32 mid = (lo + hi) / 2, g = t + 16 + 12 * mid;
            tu32 s = t_u32(f, g), e = t_u32(f, g + 4);
            if (cp < s) hi = mid;
            else if (cp > e) lo = mid + 1;
            else { tu32 gl = t_u32(f, g + 8) + (cp - s); return gl < (tu32)f->num_glyphs ? gl : 0; }
        }
        return 0;
    }
    if (cp > 0xFFFF) return 0;
    tu32 segs = t_u16(f, t + 6) / 2, ends = t + 14, starts = ends + 2 * segs + 2, deltas = starts + 2 * segs, ranges = deltas + 2 * segs;
    tu32 lo = 0, hi = segs;
    while (lo < hi) {
        tu32 mid = (lo + hi) / 2;
        if (cp > t_u16(f, ends + 2 * mid)) lo = mid + 1; else hi = mid;
    }
    if (lo >= segs) return 0;
    tu32 start = t_u16(f, starts + 2 * lo);
    if (cp < start) return 0;
    tu32 delta = t_u16(f, deltas + 2 * lo), ro = t_u16(f, ranges + 2 * lo), g;
    if (!ro) g = (cp + delta) & 0xFFFF;
    else {
        g = t_u16(f, ranges + 2 * lo + ro + 2 * (cp - start));
        if (g) g = (g + delta) & 0xFFFF;
    }
    return g < (tu32)f->num_glyphs ? g : 0;
}

void ttf_hmetrics(const ttf_face *f, unsigned int g, int *adv, int *lsb)
{
    tu32 nh = (tu32)f->num_hmetrics;
    if (g < nh) { *adv = (int)t_u16(f, f->hmtx + 4 * g); *lsb = t_s16(f, f->hmtx + 4 * g + 2); }
    else { *adv = (int)t_u16(f, f->hmtx + 4 * (nh - 1)); *lsb = t_s16(f, f->hmtx + 4 * nh + 2 * (g - nh)); }
}

/* the first horizontal format-0 kern subtable */
static tu32 kern_sub(const ttf_face *f, tu32 *npairs)
{
    if (!f->kern || t_u16(f, f->kern) != 0) return 0;
    tu32 n = t_u16(f, f->kern + 2), o = f->kern + 4;
    for (tu32 i = 0; i < n && o < f->size; i++) {
        tu32 len = t_u16(f, o + 2), cov = t_u16(f, o + 4);
        if ((cov >> 8) == 0 && (cov & 1) && !(cov & 4)) { *npairs = t_u16(f, o + 6); return o + 14; }
        if (len < 6) break;
        o += len;
    }
    return 0;
}

int ttf_kerning(const ttf_face *f, unsigned int l, unsigned int r)
{
    tu32 n = 0, p = kern_sub(f, &n), key = (tu32)l << 16 | (r & 0xFFFF), lo = 0, hi = n;
    if (!p) return 0;
    while (lo < hi) {
        tu32 mid = (lo + hi) / 2, k = t_u32(f, p + 6 * mid);
        if (k < key) lo = mid + 1; else if (k > key) hi = mid; else return t_s16(f, p + 6 * mid + 4);
    }
    return 0;
}

int ttf_kern_pairs(const ttf_face *f) { tu32 n = 0; return kern_sub(f, &n) ? (int)n : 0; }
int ttf_kern_pair(const ttf_face *f, int i, unsigned int *l, unsigned int *r, int *v)
{
    tu32 n = 0, p = kern_sub(f, &n);
    if (!p || i < 0 || (tu32)i >= n) return 0;
    *l = t_u16(f, p + 6 * (tu32)i); *r = t_u16(f, p + 6 * (tu32)i + 2); *v = t_s16(f, p + 6 * (tu32)i + 4);
    return 1;
}

/* ==== outlines -> line segments ========================================== */
typedef struct { float x0, y0, x1, y1; } seg_t;
typedef struct {
    seg_t *s; int n, cap, oom;
    float scale, shear;                 /* font units -> pixels (y up) */
    void (*fn)(void *, float, float, float, float); void *ctx;
} sink_t;
typedef struct { float a, b, c, d, e, f; } xform;   /* x' = a x + c y + e, y' = b x + d y + f */

static void sink_line(sink_t *k, float x0, float y0, float x1, float y1)
{
    if (k->fn) { k->fn(k->ctx, x0, y0, x1, y1); k->n++; return; }
    if (k->n == k->cap) {
        int nc = k->cap ? k->cap * 2 : 256;
        seg_t *ns = TTF_ALLOC(sizeof(seg_t) * (unsigned long long)nc);
        if (!ns) { k->oom = 1; return; }
        if (k->s) { memcpy(ns, k->s, sizeof(seg_t) * (unsigned long long)k->n); TTF_FREE(k->s); }
        k->s = ns; k->cap = nc;
    }
    seg_t *s = &k->s[k->n++];
    s->x0 = x0; s->y0 = y0; s->x1 = x1; s->y1 = y1;
}

static void to_px(sink_t *k, const xform *m, float x, float y, float *ox, float *oy)
{
    float fx = m->a * x + m->c * y + m->e, fy = m->b * x + m->d * y + m->f;
    *oy = fy * k->scale;
    *ox = fx * k->scale + k->shear * *oy;
}

static void sink_quad(sink_t *k, float x0, float y0, float cx, float cy, float x1, float y1)
{
    float ddx = x0 - 2 * cx + x1, ddy = y0 - 2 * cy + y1, devsq = ddx * ddx + ddy * ddy;
    if (devsq < 0.333f) { sink_line(k, x0, y0, x1, y1); return; }
    int n = 1 + (int)__builtin_sqrtf(__builtin_sqrtf(3.0f * devsq));
    if (n > 64) n = 64;
    float px = x0, py = y0;
    for (int i = 1; i <= n; i++) {
        float t = (float)i / n, u = 1 - t;
        float x = u * u * x0 + 2 * u * t * cx + t * t * x1, y = u * u * y0 + 2 * u * t * cy + t * t * y1;
        sink_line(k, px, py, x, y);
        px = x; py = y;
    }
}

/* one contour of on/off-curve points (already in pixels) */
static void contour(sink_t *k, const float *xs, const float *ys, const tu8 *on, int n)
{
    if (n < 2) return;
    float sx, sy;                           /* the start: an on-curve point */
    int first;
    if (on[0]) { sx = xs[0]; sy = ys[0]; first = 1; }
    else if (on[n - 1]) { sx = xs[n - 1]; sy = ys[n - 1]; first = 0; n--; }
    else { sx = (xs[0] + xs[n - 1]) / 2; sy = (ys[0] + ys[n - 1]) / 2; first = 0; }
    float cx = sx, cy = sy, qx = 0, qy = 0;
    int have_ctrl = 0;
    for (int i = first; i < n; i++) {
        float x = xs[i], y = ys[i];
        if (on[i]) {
            if (have_ctrl) sink_quad(k, cx, cy, qx, qy, x, y); else sink_line(k, cx, cy, x, y);
            cx = x; cy = y; have_ctrl = 0;
        } else {
            if (have_ctrl) {
                float mx = (qx + x) / 2, my = (qy + y) / 2;
                sink_quad(k, cx, cy, qx, qy, mx, my);
                cx = mx; cy = my;
            }
            qx = x; qy = y; have_ctrl = 1;
        }
    }
    if (have_ctrl) sink_quad(k, cx, cy, qx, qy, sx, sy); else sink_line(k, cx, cy, sx, sy);
}

static int glyph_range(const ttf_face *f, tu32 g, tu32 *off, tu32 *len)
{
    if (g >= (tu32)f->num_glyphs) return 0;
    tu32 a, b;
    if (f->loca_long) { a = t_u32(f, f->loca + 4 * g); b = t_u32(f, f->loca + 4 * g + 4); }
    else { a = 2 * t_u16(f, f->loca + 2 * g); b = 2 * t_u16(f, f->loca + 2 * g + 2); }
    if (b <= a || f->glyf + b > f->size) return 0;
    *off = f->glyf + a; *len = b - a;
    return 1;
}

static void glyph_outline(const ttf_face *f, tu32 g, const xform *m, sink_t *k, int depth)
{
    tu32 o, len;
    if (depth > 8 || !glyph_range(f, g, &o, &len) || len < 10) return;
    int nc = t_s16(f, o);
    if (nc >= 0) {
        tu32 p = o + 10, ins = t_u16(f, p + 2 * (tu32)nc);
        int npts = nc ? (int)t_u16(f, p + 2 * (tu32)(nc - 1)) + 1 : 0;
        if (npts <= 0 || npts > 0x7FFF) return;
        tu32 fl = p + 2 * (tu32)nc + 2 + ins;
        tu8 *flags = TTF_ALLOC((unsigned long long)npts * 9);
        float *xs = TTF_ALLOC(sizeof(float) * 2 * (unsigned long long)npts);
        if (!flags || !xs) { if (flags) TTF_FREE(flags); if (xs) TTF_FREE(xs); k->oom = 1; return; }
        float *ys = xs + npts;
        for (int i = 0; i < npts; ) {         /* flags with repeats */
            tu8 v = (tu8)t_u8(f, fl++);
            flags[i++] = v;
            if (v & 8) { tu32 r = t_u8(f, fl++); while (r-- && i < npts) flags[i++] = v; }
        }
        int x = 0, y = 0;
        tu32 q = fl;
        for (int i = 0; i < npts; i++) {
            tu8 v = flags[i];
            if (v & 2) { int d = (int)t_u8(f, q++); x += (v & 16) ? d : -d; }
            else if (!(v & 16)) { x += t_s16(f, q); q += 2; }
            xs[i] = (float)x;
        }
        for (int i = 0; i < npts; i++) {
            tu8 v = flags[i];
            if (v & 4) { int d = (int)t_u8(f, q++); y += (v & 32) ? d : -d; }
            else if (!(v & 32)) { y += t_s16(f, q); q += 2; }
            ys[i] = (float)y;
        }
        for (int i = 0; i < npts; i++) { float px, py; to_px(k, m, xs[i], ys[i], &px, &py); xs[i] = px; ys[i] = py; flags[i] &= 1; }
        int start = 0;
        for (int c = 0; c < nc; c++) {
            int end = (int)t_u16(f, p + 2 * (tu32)c);
            if (end >= npts || end < start) break;
            contour(k, xs + start, ys + start, flags + start, end - start + 1);
            start = end + 1;
        }
        TTF_FREE(flags);
        TTF_FREE(xs);
        return;
    }
    /* composite glyph */
    tu32 p = o + 10;
    for (int guard = 0; guard < 64; guard++) {
        tu32 fl = t_u16(f, p), gi = t_u16(f, p + 2);
        p += 4;
        float dx, dy;
        if (fl & 1) { dx = (float)t_s16(f, p); dy = (float)t_s16(f, p + 2); p += 4; }
        else { dx = (float)(signed char)t_u8(f, p); dy = (float)(signed char)t_u8(f, p + 1); p += 2; }
        if (!(fl & 2)) dx = dy = 0;               /* point matching: not supported, placed at the origin */
        float a = 1, b = 0, c = 0, d = 1;
        if (fl & 8) { a = d = t_s16(f, p) / 16384.0f; p += 2; }
        else if (fl & 0x40) { a = t_s16(f, p) / 16384.0f; d = t_s16(f, p + 2) / 16384.0f; p += 4; }
        else if (fl & 0x80) { a = t_s16(f, p) / 16384.0f; b = t_s16(f, p + 2) / 16384.0f; c = t_s16(f, p + 4) / 16384.0f; d = t_s16(f, p + 6) / 16384.0f; p += 8; }
        if (fl & 0x800) { float ex = dx, ey = dy; dx = a * ex + c * ey; dy = b * ex + d * ey; }   /* SCALED_COMPONENT_OFFSET */
        xform t;                                   /* m o component */
        t.a = m->a * a + m->c * b; t.b = m->b * a + m->d * b;
        t.c = m->a * c + m->c * d; t.d = m->b * c + m->d * d;
        t.e = m->a * dx + m->c * dy + m->e; t.f = m->b * dx + m->d * dy + m->f;
        glyph_outline(f, gi, &t, k, depth + 1);
        if (!(fl & 0x20)) break;
    }
}

int ttf_outline(const ttf_face *f, unsigned int glyph, float scale,
                void (*fn)(void *ctx, float x0, float y0, float x1, float y1), void *ctx)
{
    sink_t k; memset(&k, 0, sizeof k);
    k.scale = scale; k.fn = fn; k.ctx = ctx;
    xform id = { 1, 0, 0, 1, 0, 0 };
    glyph_outline(f, glyph, &id, &k, 0);
    return k.n;
}

/* ==== the coverage rasteriser ============================================ */
/* Signed area of each line segment, accumulated per pixel; a running sum
 * along each row gives the exact covered area (non-zero for ordinary,
 * non-overlapping outlines). (x, y) here: pixels, y down, x >= 0. */
static void acc_line(float *acc, int stride, int h, float x0, float y0, float x1, float y1)
{
    if (t_abs(y0 - y1) <= 1e-6f) return;
    float dir;
    if (y0 < y1) dir = 1; else { dir = -1; float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    float dxdy = (x1 - x0) / (y1 - y0), x = x0;
    if (y0 < 0) { x -= y0 * dxdy; y0 = 0; }
    int ystart = (int)y0, yend = (int)t_ceil(y1);
    if (yend > h) yend = h;
    for (int y = ystart; y < yend; y++) {
        float *row = acc + (long long)y * stride;
        float ytop = (float)y > y0 ? (float)y : y0, ybot = (float)(y + 1) < y1 ? (float)(y + 1) : y1;
        float dy = ybot - ytop, xnext = x + dxdy * dy, d = dy * dir;
        float xa = x < xnext ? x : xnext, xb = x < xnext ? xnext : x;
        if (xa < 0) xa = 0;
        if (xb < 0) xb = 0;
        float xa_floor = t_floor(xa);
        int xai = (int)xa_floor, xbi = (int)t_ceil(xb);
        if (xai >= stride - 1) { x = xnext; continue; }
        if (xbi > stride - 1) xbi = stride - 1;
        if (xbi <= xai + 1) {
            float xmf = 0.5f * (x + xnext) - xa_floor;
            row[xai] += d - d * xmf;
            row[xai + 1] += d * xmf;
        } else {
            float s = 1.0f / (xb - xa), xaf = xa - xa_floor;
            float a0 = 0.5f * s * (1 - xaf) * (1 - xaf);
            float xbf = xb - (float)xbi + 1.0f, am = 0.5f * s * xbf * xbf;
            row[xai] += d * a0;
            if (xbi == xai + 2) row[xai + 1] += d * (1 - a0 - am);
            else {
                float a1 = s * (1.5f - xaf);
                row[xai + 1] += d * (a1 - a0);
                for (int xi = xai + 2; xi < xbi - 1; xi++) row[xi] += d * s;
                float a2 = a1 + (float)(xbi - xai - 3) * s;
                row[xbi - 1] += d * (1 - a2 - am);
            }
            row[xbi] += d * am;
        }
        x = xnext;
    }
}

void ttf_free_bitmap(ttf_bitmap *b) { if (b->cov) TTF_FREE(b->cov); b->cov = 0; b->w = b->h = 0; }

int ttf_render(const ttf_face *f, unsigned int glyph, float scale, float shear, float embolden, float dx, ttf_bitmap *out)
{
    memset(out, 0, sizeof *out);
    sink_t k; memset(&k, 0, sizeof k);
    k.scale = scale; k.shear = shear;
    xform id = { 1, 0, 0, 1, 0, 0 };
    glyph_outline(f, glyph, &id, &k, 0);
    if (k.oom) { if (k.s) TTF_FREE(k.s); return -1; }
    if (!k.n) { if (k.s) TTF_FREE(k.s); return 0; }
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    for (int i = 0; i < k.n; i++) {
        seg_t *s = &k.s[i];
        s->x0 += dx; s->x1 += dx;
        float lx = s->x0 < s->x1 ? s->x0 : s->x1, hx = s->x0 < s->x1 ? s->x1 : s->x0;
        float ly = s->y0 < s->y1 ? s->y0 : s->y1, hy = s->y0 < s->y1 ? s->y1 : s->y0;
        if (lx < minx) minx = lx;
        if (hx > maxx) maxx = hx;
        if (ly < miny) miny = ly;
        if (hy > maxy) maxy = hy;
    }
    int left = (int)t_floor(minx), top = (int)t_ceil(maxy), bottom = (int)t_floor(miny);
    int w = (int)t_ceil(maxx) - left, h = top - bottom;
    if (w <= 0 || h <= 0 || w > 2048 || h > 2048) { TTF_FREE(k.s); return 0; }
    int ext = embolden > 0 ? (int)t_ceil(embolden) : 0, stride = w + 2;
    float *acc = TTF_ALLOC(sizeof(float) * (unsigned long long)stride * (unsigned long long)h);
    unsigned char *cov = TTF_ALLOC((unsigned long long)(w + ext) * (unsigned long long)h);
    if (!acc || !cov) { if (acc) TTF_FREE(acc); if (cov) TTF_FREE(cov); TTF_FREE(k.s); return -1; }
    memset(acc, 0, sizeof(float) * (unsigned long long)stride * (unsigned long long)h);
    for (int i = 0; i < k.n; i++) {
        seg_t *s = &k.s[i];
        acc_line(acc, stride, h, s->x0 - (float)left, (float)top - s->y0, s->x1 - (float)left, (float)top - s->y1);
    }
    TTF_FREE(k.s);
    int W = w + ext;
    for (int y = 0; y < h; y++) {
        float a = 0, *row = acc + (long long)y * stride;
        unsigned char *o = cov + (long long)y * W;
        for (int x = 0; x < W; x++) {
            if (x < stride) a += row[x];
            float v = t_abs(a);
            if (x >= w) v = 0;
            o[x] = (unsigned char)(v >= 1 ? 255 : (int)(v * 255.0f + 0.5f));
        }
        if (ext) {                               /* synthetic bold: union with copies shifted right */
            for (int x = W - 1; x >= 0; x--) {
                int c = o[x];
                for (int e = 1; e <= ext; e++) {
                    if (x - e < 0) break;
                    float wgt = (float)e <= embolden ? 1.0f : embolden - (float)(e - 1);
                    int b = (int)(o[x - e] * wgt);
                    c = 255 - (255 - c) * (255 - b) / 255;
                }
                o[x] = (unsigned char)c;
            }
        }
    }
    TTF_FREE(acc);
    out->w = W; out->h = h; out->left = left; out->top = top; out->cov = cov;
    return 0;
}
