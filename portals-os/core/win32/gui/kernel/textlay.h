/*
 * textlay.h - laying out text that is not one glyph per character from left
 * to right (part of font.c): right-to-left letters, joining forms, combining
 * marks, the direction controls.
 *
 * A line of UTF-16 becomes
 *   levels      the Unicode Bidirectional Algorithm (../font/bidi.c)
 *   runs        cut where the level, the face or the script changes; a mark
 *               stays with its base, in a face that has both
 *   glyphs      ../font/shape.c, scaled to pixels
 *   positions   runs reordered (rule L2), marks at their offsets
 * and for every UTF-16 unit its left and right edge and level, from which
 * carets, selections and widths are taken. The marks of a cluster have no
 * width; a ligature is shared evenly between its letters.
 *
 * w32_text_complex (w32.h) is the test that keeps ordinary text on the direct path. The
 * last few layouts are kept: measuring, drawing and placing the caret ask
 * for the same line one after the other. Under w32_lock, like font.c.
 */
#ifndef PORTALS_TEXTLAY_H
#define PORTALS_TEXTLAY_H

typedef struct { kface *k; u32 gid; int x, y, pen, cl, units; } lglyph;       /* k NULL: nothing to draw. pen: where its cluster begins; cl, units: the cluster's text */
typedef struct {
    finst *in; u32 gen, stamp;
    int flags, n, ng, w;
    wchar *s;                                    /* one allocation: s, g, xl, xr, lev */
    lglyph *g;
    int *xl, *xr;
    u8 *lev;
} layout;
#define NLAY 12
static layout lays[NLAY];
static u32 lay_stamp;

static int glyph_adv(const finst *in, kface *k, u32 gid)
{
    int adv, lsb;
    ttf_hmetrics(&k->tt, gid, &adv, &lsb);
    const int a = round_i(adv * ((float)in->em / (float)k->tt.upem));
    return a && in->synth_bold ? a + (int)(in->embolden + 0.99f) : a;
}

/* shape one run of one face; the glyphs go to out in visual order with pen positions from *pen.
 * Advances are rounded to pixels one by one, as for ordinary text; those of joined scripts are
 * added up exactly, so that the strokes keep meeting. Returns the glyphs, -1 without memory. */
static int lay_run(const finst *in, kface *k, const u32 *cps, int n, int script, int rtl, shape_glyph *tmp, int max, lglyph *out, int *advs, int *pen)
{
    const int m = shape_run(&k->tt, cps, n, script, rtl ? SHAPE_RTL : 0, tmp, max);
    if (m < 0) return -1;
    const float sc = (float)in->em / (float)k->tt.upem;
    const int joined = script == SHAPE_ARABIC, start = *pen, bold = in->synth_bold ? (int)(in->embolden + 0.99f) : 0;
    float exact = 0;
    for (int i = 0; i < m; i++) {
        const int x = joined ? start + round_i(exact) : *pen;
        const float a = tmp[i].adv * sc;
        out[i].k = k; out[i].gid = tmp[i].gid; out[i].cl = tmp[i].cluster;
        out[i].x = joined ? start + round_i(exact + tmp[i].x * sc) : x + round_i(tmp[i].x * sc);
        out[i].y = round_i(tmp[i].y * sc);
        exact += a;
        if (tmp[i].adv && bold) exact += bold;
        *pen = joined ? start + round_i(exact) : x + round_i(a) + (tmp[i].adv ? bold : 0);
        advs[i] = *pen - x;
        out[i].pen = x;
    }
    return m;
}

static int is_mark(u32 c) { return c >= 0x300 && uc_combining(c) != 0; }
static int is_format(u32 c) { return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF; }

static int lay_has(kface *k, const u32 *c, int n)                        /* a base and its marks, composed or not */
{
    u32 cur = c[0];
    int all = ttf_glyph(&k->tt, c[0]) != 0;
    for (int i = 1; i < n && all; i++) {
        if (is_format(c[i]) || ttf_glyph(&k->tt, c[i])) continue;
        cur = uc_compose(cur, c[i]);
        all = cur && ttf_glyph(&k->tt, cur);
    }
    return all;
}
/* the face for a base with its marks: the one that would draw the base, unless only another one has all of it */
static kface *lay_face(finst *in, const u32 *c, int n)
{
    u32 g;
    kface *k = face_for(in, c[0], &g);
    if (n < 2 || lay_has(k, c, n)) return k;
    static const int order[] = { FK_SANS, FK_RTL, FK_MONO, FK_CJK, FK_OTHER };
    for (int o = 0; o < 5; o++)
        for (int i = 0; i < nfaces; i++)
            if (!faces[i]->removed && faces[i]->kind == order[o] && faces[i] != k && lay_has(faces[i], c, n)) return faces[i];
    return k;
}

static int lay_decode(const wchar *s, int n, u32 *cps, int *map)                    /* map[m] = n */
{
    int m = 0;
    for (int i = 0; i < n; m++) { map[m] = i; cps[m] = next_cp(s, n, &i); }
    map[m] = n;
    return m;
}

typedef struct { int a, b, script; kface *k; u8 lev; } lrun;                          /* [a, b) characters; k NULL: a tab or control character */

static int lay_build(layout *l, finst *in, const wchar *s, int n, int flags)
{
    int ok = 0;
    const size_t un = (size_t)n;
    u32 *cps = kmalloc(un * 4 + 4);
    int *map = kmalloc(un * 4 + 8), *order = kmalloc(un * 4 + 4), *advs = NULL;
    u8 *lev = kmalloc(un + 1), *rl = kmalloc(un + 1);
    lrun *run = kmalloc(sizeof(lrun) * (un + 1));
    shape_glyph *tmp = NULL;
    const int cap = 3 * n + 32;                                                             /* glyphs: decomposition and one-to-many substitutions */
    memset(l, 0, sizeof *l);
    char *mem = kmalloc(sizeof(lglyph) * (size_t)cap + un * 11 + 16);
    tmp = kmalloc(sizeof(shape_glyph) * (size_t)cap); advs = kmalloc(sizeof(int) * (size_t)cap);
    if (!cps || !map || !order || !lev || !rl || !run || !mem || !tmp || !advs) goto done;
    l->g = (lglyph *)(void *)mem; mem += sizeof(lglyph) * (size_t)cap;
    l->xl = (int *)(void *)mem; mem += un * 4; l->xr = (int *)(void *)mem; mem += un * 4;
    l->s = (wchar *)(void *)mem; mem += un * 2; l->lev = (u8 *)mem;
    memcpy(l->s, s, un * 2);
    const int m = lay_decode(s, n, cps, map);
    if (bidi_levels(cps, NULL, m, flags & TL_RTL ? 1 : 0, lev) < 0) goto done;
    /* runs */
    int nr = 0;
    for (int i = 0; i < m; ) {
        int e = i + 1;
        const int ctl = cps[i] < 32;
        while (!ctl && e < m && (is_mark(cps[e]) || cps[e] == 0x200D || cps[e] == 0x200C) && lev[e] == lev[i]) e++;      /* the cluster */
        kface *k = ctl ? NULL : is_format(cps[i]) && i > 0 && nr && run[nr - 1].k ? run[nr - 1].k : is_format(cps[i]) ? in->face : lay_face(in, cps + i, e - i);
        int sc = -1;
        for (int j = i; j < e && sc < 0; j++) sc = shape_script(cps[j]);
        lrun *p = nr ? &run[nr - 1] : NULL;
        if (p && !ctl && p->k == k && p->lev == lev[i] && (sc < 0 || p->script < 0 || p->script == sc)) { p->b = e; if (p->script < 0) p->script = sc; }
        else { run[nr] = (lrun){ i, e, sc, k, lev[i] }; nr++; }
        i = e;
    }
    for (int i = 0; i < nr; i++) rl[i] = run[i].lev;
    bidi_reorder(rl, nr, order);
    /* shape them in visual order */
    int pen = 0, ng = 0;
    for (int v = 0; v < nr; v++) {
        const lrun *r = &run[order[v]];
        const int rn = r->b - r->a;
        if (!r->k) {
            const int w = cp_adv(in, cps[r->a]);
            if (ng >= cap) goto done;
            l->g[ng++] = (lglyph){ NULL, 0, pen, 0, pen, map[r->a], map[r->b] - map[r->a] };
            for (int u = map[r->a]; u < map[r->b]; u++) { l->xl[u] = pen; l->xr[u] = u == map[r->a] ? pen + w : pen; l->lev[u] = r->lev; }
            pen += w;
            continue;
        }
        lglyph *g = l->g + ng;
        const int start = pen;
        const int c = lay_run(in, r->k, cps + r->a, rn, r->script < 0 ? SHAPE_LATIN : r->script, r->lev & 1, tmp, cap - ng, g, advs, &pen);
        if (c < 0) goto done;
        for (int u = map[r->a]; u < map[r->b]; u++) { l->xl[u] = l->xr[u] = -1; l->lev[u] = r->lev; }
        int before = rn;                                                                      /* right-to-left: the cluster to the left comes later in the text */
        for (int i = 0; i < c; ) {                                                            /* clusters: glyphs that stand together */
            int j = i, x0 = g[i].pen, w = 0;
            const int cl = g[i].cl;
            for (; j < c && g[j].cl == cl; j++) w += advs[j];
            int next = r->lev & 1 ? before : j < c ? g[j].cl : rn;
            if (next <= cl) next = cl + 1;
            before = cl;
            int bases = 0, seen = 0;
            for (int q = cl; q < next; q++) if (!is_mark(cps[r->a + q]) && !is_format(cps[r->a + q])) bases++;
            if (!bases) bases = 1;
            const int u0 = map[r->a + cl], u1 = map[r->a + next];
            for (int q = cl; q < next; q++) {
                const int b = !is_mark(cps[r->a + q]) && !is_format(cps[r->a + q]);
                const int s0 = b ? seen : seen > 0 ? seen : 0, s1 = b ? ++seen : s0;
                int lx = x0 + w * s0 / bases, rx = x0 + w * s1 / bases;
                if (s0 == s1 && bases == 1 && !seen && next - cl == 1) rx = x0 + w;                 /* a mark alone */
                if (r->lev & 1) { const int t = 2 * x0 + w - lx; lx = 2 * x0 + w - rx; rx = t; }
                for (int u = map[r->a + q]; u < map[r->a + q + 1]; u++) {
                    l->xl[u] = lx; l->xr[u] = rx;
                    if (u > map[r->a + q]) { if (r->lev & 1) l->xr[u] = lx; else l->xl[u] = rx; }      /* a low surrogate: after its pair */
                }
            }
            for (int q = i; q < j; q++) { g[q].cl = u0; g[q].units = u1 - u0; g[q].pen = x0; }
            i = j;
        }
        for (int u = map[r->a], x = r->lev & 1 ? pen : start; u < map[r->b]; u++) { if (l->xl[u] < 0) l->xl[u] = l->xr[u] = x; else x = r->lev & 1 ? l->xl[u] : l->xr[u]; }   /* what left no glyph */
        ng += c;
    }
    l->ng = ng; l->w = pen; l->n = n; l->in = in; l->gen = font_gen; l->flags = flags;
    ok = 1;
done:
    if (!ok) { kfree(l->g ? (void *)l->g : (void *)mem); memset(l, 0, sizeof *l); }
    kfree(cps); kfree(map); kfree(order); kfree(advs); kfree(lev); kfree(rl); kfree(run); kfree(tmp);
    return ok;
}

static const layout *lay_get(finst *in, const wchar *s, int n, int flags)
{
    if (n <= 0 || n > 8192) return NULL;
    layout *old = &lays[0];
    for (int i = 0; i < NLAY; i++) {
        layout *l = &lays[i];
        if (l->g && l->in == in && l->gen == font_gen && l->n == n && l->flags == flags && !memcmp(l->s, s, (size_t)n * 2)) { l->stamp = ++lay_stamp; return l; }
        if (l->stamp < old->stamp) old = l;
    }
    kfree(old->g);
    old->g = NULL;
    if (!lay_build(old, in, s, n, flags)) return NULL;
    old->stamp = ++lay_stamp;
    return old;
}

/* TL_LEVELS: the level and script of each UTF-16 unit; the paragraph level, -1 without memory */
static int lay_levels(const wchar *s, int n, int flags, u8 *lev, u8 *script)
{
    u32 *cps = kmalloc((size_t)n * 4 + 4);
    int *map = kmalloc((size_t)n * 4 + 8), base = -1;
    u8 *l = kmalloc((size_t)n + 1);
    if (cps && map && l) {
        const int m = lay_decode(s, n, cps, map);
        base = bidi_levels(cps, NULL, m, flags & TL_AUTO ? 2 : flags & TL_RTL ? 1 : 0, l);
        for (int i = 0; i < m && base >= 0; i++) for (int u = map[i]; u < map[i + 1]; u++) { lev[u] = l[i]; script[u] = (u8)(shape_script(cps[i]) + 1); }
    }
    kfree(cps); kfree(map); kfree(l);
    return base;
}

/* TL_SHAPE: one run in the instance's face; the glyphs, -1 no room or memory, -2 a character is not in the font */
static int lay_shape_run(finst *in, const wchar *s, int n, int flags, int script, tl_glyph *out, int max)
{
    u32 *cps = kmalloc((size_t)n * 4 + 4);
    int *map = kmalloc((size_t)n * 4 + 8), *advs = kmalloc((size_t)max * 4), r = -1, pen = 0;
    shape_glyph *tmp = kmalloc(sizeof(shape_glyph) * (size_t)max);
    lglyph *g = kmalloc(sizeof(lglyph) * (size_t)max);
    if (cps && map && advs && tmp && g) {
        const int m = lay_decode(s, n, cps, map), rtl = flags & TL_RTL;
        for (int i = 0; i < m && r != -2 && !(flags & TL_NOTDEF); ) {
            int e = i + 1;
            while (e < m && is_mark(cps[e])) e++;
            if (cps[i] >= 32 && !is_format(cps[i]) && !lay_has(in->face, cps + i, e - i)) r = -2;
            i = e;
        }
        if (r != -2) r = lay_run(in, in->face, cps, m, script < 0 || script > SHAPE_OTHER ? SHAPE_LATIN : script, rtl, tmp, max, g, advs, &pen);
        for (int i = 0; i < r; i++) {
            tl_glyph *o = &out[rtl && (flags & TL_LOGICAL) ? r - 1 - i : i];
            const u32 c = cps[g[i].cl];
            o->gid = (u16)g[i].gid; o->cluster = map[g[i].cl]; o->adv = advs[i]; o->x = g[i].x - g[i].pen; o->y = g[i].y;
            o->flags = (u16)((!tmp[i].adv && !is_format(c) ? 1 : 0) | (is_format(c) ? 2 : 0));
        }
    }
    kfree(cps); kfree(map); kfree(advs); kfree(tmp); kfree(g);
    return r;
}
#endif
