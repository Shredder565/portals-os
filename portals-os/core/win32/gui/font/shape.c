/*
 * shape.c - OpenType shaping. See shape.h. Include it after ttf.c and
 * bidi.c (it uses their static readers and character properties).
 */
#include "shape.h"

/* ---- a glyph while it is worked on ---- */
typedef struct {
    tu32 gid, cp;
    int cl;
    int adv, x, y;
    int chain;                                  /* attachment: the parent's distance (GPOS), 0 none */
    tu8 cls, mac;                               /* GDEF: class (1 base, 2 ligature, 3 mark, 4 component), mark attachment class */
    tu8 lig, comp, ncomp;                       /* ligature it is or belongs to, component (marks), number of components */
    tu8 multi;                                  /* made by a one-to-many substitution: its number + 1 */
    tu8 form, kind, cursive, ccc;               /* joining form; K_* below; attachment type */
} sg;
enum { K_NORMAL, K_IGNORE, K_ZWJ, K_ZWNJ };      /* default ignorable characters */
enum { F_NONE, F_ISOL, F_FINA, F_FIN2, F_FIN3, F_MEDI, F_MED2, F_INIT };

typedef struct {
    const ttf_face *f;
    sg *g; int n, cap;
    tu32 gdef, cdef, mdef, msets;                /* GDEF: glyph classes, mark attachment classes, mark sets */
    int rtl, gpos;                              /* working on GPOS? */
    tu32 table, lookups;                         /* GSUB or GPOS, its LookupList */
    int form;                                   /* only glyphs of this joining form (0: all) */
    int manual_zwj;                             /* ZWJ is a character like others to this feature */
    int next, lig_id;
    tu32 props;                                  /* the current lookup's flags | mark set << 16 */
    int budget;
} sh;

/* ==== tables =================================================================================== */
static int s_coverage(const sh *s, tu32 t, tu32 g)                       /* the coverage index, -1 not covered */
{
    if (!t) return -1;
    const tu32 fmt = t_u16(s->f, t), n = t_u16(s->f, t + 2);
    tu32 lo = 0, hi = n;
    if (fmt == 1) {
        while (lo < hi) { tu32 m = (lo + hi) / 2, x = t_u16(s->f, t + 4 + 2 * m); if (x < g) lo = m + 1; else if (x > g) hi = m; else return (int)m; }
    } else if (fmt == 2) {
        while (lo < hi) {
            const tu32 m = (lo + hi) / 2, r = t + 4 + 6 * m;
            if (t_u16(s->f, r + 2) < g) lo = m + 1; else if (t_u16(s->f, r) > g) hi = m; else return (int)(t_u16(s->f, r + 4) + g - t_u16(s->f, r));
        }
    }
    return -1;
}
static tu32 s_class(const sh *s, tu32 t, tu32 g)
{
    if (!t) return 0;
    const tu32 fmt = t_u16(s->f, t);
    if (fmt == 1) { const tu32 a = t_u16(s->f, t + 2), n = t_u16(s->f, t + 4); return g >= a && g - a < n ? t_u16(s->f, t + 6 + 2 * (g - a)) : 0; }
    if (fmt == 2) {
        tu32 lo = 0, hi = t_u16(s->f, t + 2);
        while (lo < hi) { const tu32 m = (lo + hi) / 2, r = t + 4 + 6 * m; if (t_u16(s->f, r + 2) < g) lo = m + 1; else if (t_u16(s->f, r) > g) hi = m; else return t_u16(s->f, r + 4); }
    }
    return 0;
}
/* an Offset16 in a table; 0 if null */
static tu32 off16(const sh *s, tu32 base, tu32 at) { const tu32 o = t_u16(s->f, at); return o ? base + o : 0; }

static void set_gid(sh *s, sg *g, tu32 gid, int guess)                      /* guess: the class if there is no GDEF class table */
{
    g->gid = gid;
    g->cls = s->cdef ? (tu8)s_class(s, s->cdef, gid) : (tu8)guess;
    g->mac = g->cls == 3 && s->mdef ? (tu8)s_class(s, s->mdef, gid) : 0;
}

/* does the lookup pass over this glyph because of its flags? */
static int flag_skips(const sh *s, const sg *g, tu32 props)
{
    if (g->cls == 1 && (props & 2)) return 1;
    if (g->cls == 2 && (props & 4)) return 1;
    if (g->cls == 3) {
        if (props & 8) return 1;
        if (props & 0x10) {                                                    /* UseMarkFilteringSet */
            const tu32 set = props >> 16;
            if (!s->msets || set >= t_u16(s->f, s->msets + 2)) return 1;
            return s_coverage(s, s->msets + t_u32(s->f, s->msets + 4 + 4 * set), g->gid) < 0;
        }
        if (props & 0xFF00) return (props >> 8 & 255) != g->mac;
    }
    return 0;
}
/* characters without a shape of their own: passed over unless they match. ctx: matching a context */
static int may_skip(const sh *s, const sg *g, int ctx)
{
    if (g->kind == K_NORMAL) return 0;
    if (g->kind == K_ZWNJ) return s->gpos || ctx;
    if (g->kind == K_ZWJ) return s->gpos || ctx || !s->manual_zwj;
    return 1;
}

/* a matcher: does glyph g fit value v? */
typedef struct { int kind; tu32 t; } matcher;                                    /* 0 glyph id, 1 class (t: class table), 2 coverage (t: offsets are from here) */
static int fits(const sh *s, const matcher *m, tu32 v, const sg *g)
{
    if (m->kind == 0) return g->gid == v;
    if (m->kind == 1) return s_class(s, m->t, g->gid) == v;
    return v && s_coverage(s, m->t + v, g->gid) >= 0;
}
/* the next glyph from i in direction dir that the sequence sees and that fits the value at list; -1 none.
 * list 0: any glyph */
static int step(sh *s, int i, int dir, const matcher *m, tu32 list, int ctx)
{
    for (i += dir; i >= 0 && i < s->n; i += dir) {
        const sg *g = &s->g[i];
        if (flag_skips(s, g, s->props)) continue;
        const int skip = may_skip(s, g, ctx);
        const int ok = !list || fits(s, m, t_u16(s->f, list), g);
        if (ok && (!s->form || ctx == 2 || g->form == s->form) && !(skip && !list)) return i;
        if (!skip) return -1;
    }
    return -1;
}
#define MAXSEQ 64
/* match count - 1 glyphs after pos with the values at list; pos[] gets the places */
static int match_input(sh *s, int at, int count, const matcher *m, tu32 list, int ctx, int *pos)
{
    if (count < 1 || count > MAXSEQ) return 0;
    pos[0] = at;
    const sg *first = &s->g[at];
    int i = at;
    for (int k = 1; k < count; k++) {
        i = step(s, i, 1, m, list + 2 * (tu32)(k - 1), ctx);
        if (i < 0) return 0;
        pos[k] = i;
        /* a mark must belong to the same ligature (component) as the first glyph */
        const sg *g = &s->g[i];
        if (first->lig && first->comp) { if (g->lig != first->lig || g->comp != first->comp) return 0; }
        else if (g->lig && g->comp && g->lig != first->lig) {
            int j = at;                                                          /* unless that ligature is passed over by the flags */
            for (; j > 0 && s->g[j - 1].lig == g->lig; j--) if (!s->g[j - 1].comp) { j--; break; }
            if (!(j < at && s->g[j].lig == g->lig && !s->g[j].comp && flag_skips(s, &s->g[j], s->props))) return 0;
        }
    }
    return 1;
}
static int match_context(sh *s, int at, int dir, int count, const matcher *m, tu32 list)
{
    for (int k = 0; k < count; k++) { at = step(s, at, dir, m, list + 2 * (tu32)k, 2); if (at < 0) return 0; }
    return 1;
}

/* ==== buffer changes =========================================================================== */
static int resize(sh *s, int at, int del, int ins)                                 /* replace del glyphs at 'at' by room for ins */
{
    const int n = s->n - del + ins;
    if (n > s->cap) return 0;
    if (ins != del) memmove(s->g + at + ins, s->g + at + del, sizeof(sg) * (unsigned long long)(s->n - at - del));
    s->n = n;
    return 1;
}
static void merge_clusters(sh *s, int a, int b)                                     /* [a, b): all get the smallest */
{
    if (b - a < 2) return;
    int c = s->g[a].cl;
    for (int i = a; i < b; i++) if (s->g[i].cl < c) c = s->g[i].cl;
    while (b < s->n && s->g[b].cl == s->g[b - 1].cl) b++;
    while (a > 0 && s->g[a - 1].cl == s->g[a].cl) a--;
    for (int i = a; i < b; i++) s->g[i].cl = c;
}

static int apply_lookup(sh *s, tu32 lookup, int at, int depth);
/* the nested lookups of a matched context: records of { sequence index, lookup } */
static void apply_records(sh *s, int count, int *pos, tu32 rec, int nrec, int depth)
{
    int end = pos[count - 1] + 1;
    for (int r = 0; r < nrec; r++) {
        const int idx = (int)t_u16(s->f, rec + 4 * (tu32)r);
        if (idx >= count || pos[idx] < 0 || pos[idx] >= s->n) continue;
        const int len = s->n;
        const tu32 props = s->props;
        apply_lookup(s, t_u16(s->f, rec + 4 * (tu32)r + 2), pos[idx], depth + 1);
        s->props = props;
        int d = s->n - len;
        if (!d) continue;
        /* the match has grown or shrunk: later places move along */
        end += d;
        if (end < pos[idx]) { d += pos[idx] - end; end = pos[idx]; }
        int next = idx + 1;
        if (d > 0) { if (count + d > MAXSEQ) break; }
        else { if (d < next - count) d = next - count; next -= d; }
        memmove(pos + next + d, pos + next, sizeof *pos * (unsigned long long)(count - next));
        next += d; count += d;
        for (int j = idx + 1; j < next; j++) pos[j] = pos[j - 1] + 1;
        for (; next < count; next++) pos[next] += d;
    }
    s->next = end > s->next ? end : s->next;
}
static int covers(const sh *s, tu32 t, int at) { return s_coverage(s, t, s->g[at].gid); }

/* (chained) contexts: GSUB 5, 6 and GPOS 7, 8 */
static int context(sh *s, tu32 t, int at, int chained, int depth)
{
    const tu32 fmt = t_u16(s->f, t);
    int pos[MAXSEQ];
    if (fmt == 3) {
        const matcher m = { 2, t };
        tu32 p = t + 2;
        int nb = 0, na = 0;
        tu32 lb = 0, la = 0;
        if (chained) { nb = (int)t_u16(s->f, p); lb = p + 2; p += 2 + 2 * (tu32)nb; }
        const int n = (int)t_u16(s->f, p), nr0 = chained ? 0 : (int)t_u16(s->f, p + 2);
        const tu32 li = p + (chained ? 2 : 4);
        p = li + 2 * (tu32)n;
        int nr = nr0;
        if (chained) { na = (int)t_u16(s->f, p); la = p + 2; p += 2 + 2 * (tu32)na; nr = (int)t_u16(s->f, p); p += 2; }
        if (n < 1 || !fits(s, &m, t_u16(s->f, li), &s->g[at]) || !match_input(s, at, n, &m, li + 2, 1, pos)) return 0;
        if (!match_context(s, at, -1, nb, &m, lb) || !match_context(s, pos[n - 1], 1, na, &m, la)) return 0;
        s->next = pos[n - 1] + 1;
        apply_records(s, n, pos, p, nr, depth);
        return 1;
    }
    if (fmt != 1 && fmt != 2) return 0;
    int ci = covers(s, off16(s, t, t + 2), at);
    if (ci < 0) return 0;
    matcher mb = { 0, 0 }, mi = { 0, 0 }, ma = { 0, 0 };
    tu32 sets = t + 4;
    if (fmt == 2) {
        if (chained) { mb = (matcher){ 1, off16(s, t, t + 4) }; mi = (matcher){ 1, off16(s, t, t + 6) }; ma = (matcher){ 1, off16(s, t, t + 8) }; sets = t + 10; }
        else { mi = (matcher){ 1, off16(s, t, t + 4) }; sets = t + 6; }
        ci = (int)s_class(s, mi.t, s->g[at].gid);
    }
    if (ci >= (int)t_u16(s->f, sets)) return 0;
    const tu32 set = off16(s, t, sets + 2 + 2 * (tu32)ci);
    const int rules = set ? (int)t_u16(s->f, set) : 0;
    for (int r = 0; r < rules && s->budget-- > 0; r++) {
        tu32 p = off16(s, set, set + 2 + 2 * (tu32)r);
        if (!p) continue;
        int nb = 0, na = 0, nr;
        tu32 lb = 0, la = 0;
        if (chained) { nb = (int)t_u16(s->f, p); lb = p + 2; p += 2 + 2 * (tu32)nb; }
        const int n = (int)t_u16(s->f, p);
        if (n < 1) continue;
        tu32 li;
        if (chained) { li = p + 2; p = li + 2 * (tu32)(n - 1); na = (int)t_u16(s->f, p); la = p + 2; p += 2 + 2 * (tu32)na; nr = (int)t_u16(s->f, p); p += 2; }
        else { nr = (int)t_u16(s->f, p + 2); li = p + 4; p = li + 2 * (tu32)(n - 1); }
        if (!match_input(s, at, n, &mi, li, 1, pos) || !match_context(s, at, -1, nb, &mb, lb) || !match_context(s, pos[n - 1], 1, na, &ma, la)) continue;
        s->next = pos[n - 1] + 1;
        apply_records(s, n, pos, p, nr, depth);
        return 1;
    }
    return 0;
}

/* ==== GSUB ===================================================================================== */
static int ncomps(const sg *g) { return g->cls == 2 && g->ncomp ? g->ncomp : 1; }
static int ligate(sh *s, int count, int *pos, tu32 lig)
{
    int mark_lig = s->g[pos[0]].cls == 3, base_lig = s->g[pos[0]].cls == 1;
    for (int k = 1; k < count; k++) if (s->g[pos[k]].cls != 3) mark_lig = base_lig = 0;
    const int real = !mark_lig && !base_lig;                               /* a ligature marks can sit on, component by component */
    int total = 0;
    for (int k = 0; k < count; k++) total += ncomps(&s->g[pos[k]]);
    merge_clusters(s, pos[0], pos[count - 1] + 1);
    sg *g = &s->g[pos[0]];
    int last_id = g->lig, last_n = ncomps(g), sofar = last_n;
    int id = 0;
    if (real) { s->lig_id = s->lig_id % 250 + 1; id = s->lig_id; }
    set_gid(s, g, lig, real ? 2 : g->cls);
    if (real) { g->lig = (tu8)id; g->comp = 0; g->ncomp = (tu8)(total > 255 ? 255 : total); if (!s->cdef) g->cls = 2; }
    g->kind = K_NORMAL;
    int w = pos[0] + 1;                                                     /* what lies between moves up behind the ligature */
    int r = w;
    for (int k = 1; k < count; k++) {
        for (; r < pos[k]; r++) {
            sg *m = &s->g[r];
            if (real) { int c = m->comp ? m->comp : last_n; m->comp = (tu8)(sofar - last_n + (c < last_n ? c : last_n)); m->lig = (tu8)id; }
            s->g[w++] = *m;
        }
        last_id = s->g[r].lig; last_n = ncomps(&s->g[r]); sofar += last_n;
        r++;
    }
    if (!mark_lig && last_id && real)                                         /* the marks after the last component */
        for (int i = r; i < s->n && s->g[i].lig == last_id && s->g[i].comp; i++) { int c = s->g[i].comp; s->g[i].comp = (tu8)(sofar - last_n + (c < last_n ? c : last_n)); s->g[i].lig = (tu8)id; }
    s->next = w;
    memmove(s->g + w, s->g + r, sizeof(sg) * (unsigned long long)(s->n - r));
    s->n -= r - w;
    return 1;
}
static int gsub(sh *s, tu32 type, tu32 t, int at, int depth)
{
    const tu32 fmt = t_u16(s->f, t);
    sg *g = &s->g[at];
    int c;
    switch (type) {
    case 1:
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0) return 0;
        if (fmt == 1) set_gid(s, g, (g->gid + t_u16(s->f, t + 4)) & 0xFFFF, g->cls);
        else if (fmt == 2 && c < (int)t_u16(s->f, t + 4)) set_gid(s, g, t_u16(s->f, t + 6 + 2 * (tu32)c), g->cls);
        else return 0;
        s->next = at + 1;
        return 1;
    case 2: {
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0 || c >= (int)t_u16(s->f, t + 4)) return 0;
        const tu32 q = off16(s, t, t + 6 + 2 * (tu32)c);
        const int n = q ? (int)t_u16(s->f, q) : 0;
        const sg o = *g;
        if (!q || !resize(s, at, 1, n)) return 0;
        if (n > 1 && !o.lig) s->lig_id = s->lig_id % 250 + 1;
        for (int k = 0; k < n; k++) {
            s->g[at + k] = o;
            if (n > 1) { s->g[at + k].multi = (tu8)(k < 250 ? k + 1 : 250); if (!o.lig) { s->g[at + k].lig = (tu8)s->lig_id; s->g[at + k].comp = (tu8)k; } }
            set_gid(s, &s->g[at + k], t_u16(s->f, q + 2 + 2 * (tu32)k), o.cls == 2 ? 1 : o.cls);
        }
        s->next = at + n;
        return 1;
    }
    case 3: {                                                               /* alternates: the first one */
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0 || c >= (int)t_u16(s->f, t + 4)) return 0;
        const tu32 q = off16(s, t, t + 6 + 2 * (tu32)c);
        if (!q || !t_u16(s->f, q)) return 0;
        set_gid(s, g, t_u16(s->f, q + 2), g->cls);
        s->next = at + 1;
        return 1;
    }
    case 4: {
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0 || c >= (int)t_u16(s->f, t + 4)) return 0;
        const tu32 q = off16(s, t, t + 6 + 2 * (tu32)c);
        const int n = q ? (int)t_u16(s->f, q) : 0;
        const matcher m = { 0, 0 };
        int pos[MAXSEQ];
        for (int k = 0; k < n && s->budget-- > 0; k++) {
            const tu32 l = off16(s, q, q + 2 + 2 * (tu32)k);
            const int cnt = l ? (int)t_u16(s->f, l + 2) : 0;
            if (!cnt || !match_input(s, at, cnt, &m, l + 4, 0, pos)) continue;
            if (cnt == 1) { set_gid(s, g, t_u16(s->f, l), g->cls); s->next = at + 1; return 1; }
            return ligate(s, cnt, pos, t_u16(s->f, l));
        }
        return 0;
    }
    case 5: return context(s, t, at, 0, depth);
    case 6: return context(s, t, at, 1, depth);
    case 8: {                                                               /* reverse chaining: one glyph, from the end */
        if (fmt != 1 || (c = covers(s, off16(s, t, t + 2), at)) < 0) return 0;
        const matcher m = { 2, t };
        tu32 p = t + 4;
        const int nb = (int)t_u16(s->f, p); const tu32 lb = p + 2; p = lb + 2 * (tu32)nb;
        const int na = (int)t_u16(s->f, p); const tu32 la = p + 2; p = la + 2 * (tu32)na;
        if (c >= (int)t_u16(s->f, p) || !match_context(s, at, -1, nb, &m, lb) || !match_context(s, at, 1, na, &m, la)) return 0;
        set_gid(s, g, t_u16(s->f, p + 2 + 2 * (tu32)c), g->cls);
        s->next = at + 1;
        return 1;
    }
    }
    return 0;
}

/* ==== GPOS ===================================================================================== */
static int popcount16(tu32 v) { int n = 0; for (; v; v &= v - 1) n++; return n; }
static void value(sh *s, tu32 fmt, tu32 p, sg *g)                                  /* a ValueRecord */
{
    if (fmt & 1) { g->x += t_s16(s->f, p); p += 2; }
    if (fmt & 2) { g->y += t_s16(s->f, p); p += 2; }
    if (fmt & 4) { g->adv += t_s16(s->f, p); p += 2; }
}
static void anchor(const sh *s, tu32 t, int *x, int *y) { *x = t_s16(s->f, t + 2); *y = t_s16(s->f, t + 4); }
static int attach(sh *s, int at, int to, int x, int y)
{
    s->g[at].x = x; s->g[at].y = y; s->g[at].chain = to - at; s->g[at].cursive = 0;
    s->next = at + 1;
    return 1;
}
static void unchain_cursive(sh *s, int i, int new_parent)                             /* turn the tree around so that i can get a parent */
{
    int guard = 0, j, chain = s->g[i].chain, y = s->g[i].y;
    if (!chain || !s->g[i].cursive) return;
    s->g[i].chain = 0;
    for (j = i + chain; j >= 0 && j < s->n && j != new_parent && guard < 256; guard++) {
        const int c = s->g[j].chain, cu = s->g[j].cursive, y2 = s->g[j].y;
        s->g[j].y = -y; s->g[j].chain = i - j; s->g[j].cursive = 1;
        if (!c || !cu) return;
        i = j; j += c; y = y2;
    }
}
static int gpos(sh *s, tu32 type, tu32 t, int at, int depth)
{
    const tu32 fmt = t_u16(s->f, t);
    sg *g = &s->g[at];
    int c;
    switch (type) {
    case 1: {
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0) return 0;
        const tu32 vf = t_u16(s->f, t + 4);
        if (fmt == 1) value(s, vf, t + 6, g);
        else if (fmt == 2 && c < (int)t_u16(s->f, t + 6)) value(s, vf, t + 8 + 2 * (tu32)popcount16(vf) * (tu32)c, g);
        else return 0;
        s->next = at + 1;
        return 1;
    }
    case 2: {
        if ((c = covers(s, off16(s, t, t + 2), at)) < 0) return 0;
        const int j = step(s, at, 1, 0, 0, 0);
        if (j < 0) return 0;
        const tu32 v1 = t_u16(s->f, t + 4), v2 = t_u16(s->f, t + 6), l1 = 2 * (tu32)popcount16(v1), l2 = 2 * (tu32)popcount16(v2);
        tu32 rec = 0;
        if (fmt == 1) {
            if (c >= (int)t_u16(s->f, t + 8)) return 0;
            const tu32 set = off16(s, t, t + 10 + 2 * (tu32)c), sz = 2 + l1 + l2;
            tu32 lo = 0, hi = set ? t_u16(s->f, set) : 0;
            while (lo < hi) { const tu32 m = (lo + hi) / 2, x = t_u16(s->f, set + 2 + sz * m); if (x < s->g[j].gid) lo = m + 1; else if (x > s->g[j].gid) hi = m; else { rec = set + 2 + sz * m + 2; break; } }
        } else if (fmt == 2) {
            const tu32 a = s_class(s, off16(s, t, t + 8), g->gid), b = s_class(s, off16(s, t, t + 10), s->g[j].gid), nb = t_u16(s->f, t + 14);
            if (a < t_u16(s->f, t + 12) && b < nb) rec = t + 16 + (a * nb + b) * (l1 + l2);
        }
        if (!rec) return 0;
        value(s, v1, rec, g);
        value(s, v2, rec + l1, &s->g[j]);
        s->next = j + (v2 != 0);
        return 1;
    }
    case 3: {                                                                         /* cursive attachment: this glyph's entry to the last one's exit */
        if (fmt != 1 || (c = covers(s, off16(s, t, t + 2), at)) < 0 || c >= (int)t_u16(s->f, t + 4)) return 0;
        const tu32 en = off16(s, t, t + 6 + 4 * (tu32)c);
        if (!en) return 0;
        const int i = step(s, at, -1, 0, 0, 0);
        if (i < 0) return 0;
        const int p = covers(s, off16(s, t, t + 2), i);
        const tu32 ex = p >= 0 && p < (int)t_u16(s->f, t + 4) ? off16(s, t, t + 8 + 4 * (tu32)p) : 0;
        if (!ex) return 0;
        int nx, ny, xx, xy;
        anchor(s, en, &nx, &ny); anchor(s, ex, &xx, &xy);
        sg *a = &s->g[i];
        if (s->rtl) { const int d = xx + a->x; a->adv -= d; a->x -= d; g->adv = nx + g->x; }
        else { a->adv = xx + a->x; const int d = nx + g->x; g->adv -= d; g->x -= d; }
        int child = i, parent = at, y = ny - xy;
        if (!(s->props & 1)) { child = at; parent = i; y = -y; }                          /* RightToLeft flag: which of the two moves up or down */
        unchain_cursive(s, child, parent);
        s->g[child].chain = parent - child; s->g[child].cursive = 1; s->g[child].y = y;
        if (s->g[parent].chain == -s->g[child].chain) { s->g[parent].chain = 0; s->g[parent].y = 0; }
        s->next = at + 1;
        return 1;
    }
    case 4: case 5: {
        if (fmt != 1 || covers(s, off16(s, t, t + 2), at) < 0) return 0;
        int j = at;                                                                       /* the glyph before the marks */
        for (;;) {
            for (j--; j >= 0 && (s->g[j].cls == 3 || s->g[j].kind != K_NORMAL); j--) { }
            if (j < 0) return 0;
            /* of a glyph that became several, marks go to the first */
            if (type == 4 && s->g[j].multi > 1 && j > 0 && s->g[j - 1].multi == s->g[j].multi - 1 && s->g[j - 1].lig == s->g[j].lig && s->g[j].lig && covers(s, off16(s, t, t + 4), j) < 0) continue;
            break;
        }
        c = covers(s, off16(s, t, t + 4), j);
        const tu32 arr = off16(s, t, t + 10);
        if (c < 0 || !arr || c >= (int)t_u16(s->f, arr)) return 0;
        const tu32 classes = t_u16(s->f, t + 6), mt = off16(s, t, t + 8);
        const int mc = covers(s, off16(s, t, t + 2), at);
        if (!mt || mc >= (int)t_u16(s->f, mt)) return 0;
        const tu32 cl = t_u16(s->f, mt + 2 + 4 * (tu32)mc), ma = off16(s, mt, mt + 4 + 4 * (tu32)mc);
        if (cl >= classes || !ma) return 0;
        tu32 ba;
        if (type == 4) ba = off16(s, arr, arr + 2 + 2 * ((tu32)c * classes + cl));
        else {
            const tu32 la = off16(s, arr, arr + 2 + 2 * (tu32)c);
            const int nc = la ? (int)t_u16(s->f, la) : 0;
            if (nc < 1) return 0;
            int k = nc - 1;                                                              /* the last component, unless the mark belongs to another */
            if (s->g[j].lig && s->g[j].lig == g->lig && g->comp) k = (g->comp < nc ? g->comp : nc) - 1;
            ba = off16(s, la, la + 2 + 2 * ((tu32)k * classes + cl));
        }
        if (!ba) return 0;
        int mx, my, bx, by;
        anchor(s, ma, &mx, &my); anchor(s, ba, &bx, &by);
        return attach(s, at, j, bx - mx, by - my);
    }
    case 6: {
        if (fmt != 1 || covers(s, off16(s, t, t + 2), at) < 0) return 0;
        const tu32 props = s->props;
        s->props &= ~0xEu;                                                                 /* only marks matter here */
        const int j = step(s, at, -1, 0, 0, 0);
        s->props = props;
        if (j < 0 || s->g[j].cls != 3) return 0;
        const sg *b = &s->g[j];
        if (b->lig == g->lig) { if (g->lig && b->comp != g->comp) return 0; }
        else if (!((g->lig && !g->comp) || (b->lig && !b->comp))) return 0;                   /* one of them is a ligature of marks */
        if ((c = covers(s, off16(s, t, t + 4), j)) < 0) return 0;
        const tu32 arr = off16(s, t, t + 10);
        if (!arr || c >= (int)t_u16(s->f, arr)) return 0;
        const tu32 classes = t_u16(s->f, t + 6), mt = off16(s, t, t + 8);
        const int mc = covers(s, off16(s, t, t + 2), at);
        if (!mt || mc >= (int)t_u16(s->f, mt)) return 0;
        const tu32 cl = t_u16(s->f, mt + 2 + 4 * (tu32)mc), ma = off16(s, mt, mt + 4 + 4 * (tu32)mc);
        if (cl >= classes || !ma) return 0;
        const tu32 ba = off16(s, arr, arr + 2 + 2 * ((tu32)c * classes + cl));
        if (!ba) return 0;
        int mx, my, bx, by;
        anchor(s, ma, &mx, &my); anchor(s, ba, &bx, &by);
        return attach(s, at, j, bx - mx, by - my);
    }
    case 7: return context(s, t, at, 0, depth);
    case 8: return context(s, t, at, 1, depth);
    }
    return 0;
}

/* ==== lookups and features ===================================================================== */
static tu32 lookup_at(const sh *s, tu32 i) { return i < t_u16(s->f, s->lookups) ? off16(s, s->lookups, s->lookups + 2 + 2 * i) : 0; }
static void use_props(sh *s, tu32 l)
{
    const tu32 fl = t_u16(s->f, l + 2);
    s->props = fl;
    if (fl & 0x10) s->props |= t_u16(s->f, l + 6 + 2 * t_u16(s->f, l + 4)) << 16;
}
static int apply_lookup(sh *s, tu32 li, int at, int depth)                                /* one glyph; 1 if it did something (s->next: where to go on) */
{
    const tu32 l = lookup_at(s, li);
    if (!l || depth > 6 || at < 0 || at >= s->n || --s->budget < 0) return 0;
    use_props(s, l);
    if (flag_skips(s, &s->g[at], s->props)) return 0;
    const tu32 type = t_u16(s->f, l), n = t_u16(s->f, l + 4);
    for (tu32 k = 0; k < n && k < 256; k++) {
        tu32 t = off16(s, l, l + 6 + 2 * k), ty = type;
        if (!t) continue;
        if (ty == (s->gpos ? 9u : 7u)) { if (t_u16(s->f, t) != 1) continue; ty = t_u16(s->f, t + 2); const tu32 o = t_u32(s->f, t + 4); if (o >= s->f->size) continue; t += o; }
        if (s->gpos ? gpos(s, ty, t, at, depth) : gsub(s, ty, t, at, depth)) return 1;
    }
    return 0;
}
static void run_lookup(sh *s, tu32 li)
{
    const tu32 l = lookup_at(s, li);
    if (!l) return;
    tu32 type = t_u16(s->f, l);
    if (type == 7 && !s->gpos) { const tu32 t = off16(s, l, l + 6); type = t ? t_u16(s->f, t + 2) : 0; }
    if (type == 8 && !s->gpos) { for (int i = s->n - 1; i >= 0; i--) if (!s->form || s->g[i].form == s->form) apply_lookup(s, li, i, 0); return; }
    for (int i = 0; i < s->n; ) {
        const int before = s->n;
        s->next = i + 1;
        if ((!s->form || s->g[i].form == s->form) && apply_lookup(s, li, i, 0)) i = s->next > i ? s->next : s->n < before ? i : i + 1;
        else i++;
        if (s->budget < 0) return;
    }
}

/* the default language system of a script in GSUB or GPOS */
static tu32 langsys(const sh *s, const char *tag)
{
    const tu32 sl = off16(s, s->table, s->table + 4), n = sl ? t_u16(s->f, sl) : 0;
    static const char *const fall[3] = { "DFLT", "dflt", "latn" };
    for (int k = -1; k < 3; k++) {
        const char *want = k < 0 ? tag : fall[k];
        for (tu32 i = 0; i < n; i++) {
            const tu32 r = sl + 2 + 6 * i;
            if (r + 6 > s->f->size || memcmp(s->f->data + r, want, 4)) continue;
            const tu32 sc = off16(s, sl, r + 4), d = sc ? off16(s, sc, sc) : 0;
            return d;
        }
    }
    return 0;
}
/* run the lookups of up to 16 features, given as "tag1tag2...", in the order of the lookup list */
static int run_features(sh *s, tu32 ls, const char *tags)
{
    const tu32 fl = off16(s, s->table, s->table + 6);
    if (!ls || !fl) return 0;
    const tu32 nf = t_u16(s->f, fl), n = t_u16(s->f, ls + 4), req = t_u16(s->f, ls + 2);
    const tu32 nl = t_u16(s->f, s->lookups);
    tu8 want[512];                                                                            /* a bit per lookup */
    int any = 0;
    memset(want, 0, sizeof want);
    for (tu32 i = 0; i <= n && i < 512; i++) {
        const tu32 fi = i < n ? t_u16(s->f, ls + 6 + 2 * i) : req;
        if (fi >= nf) continue;
        const tu32 r = fl + 2 + 6 * fi;
        if (r + 6 > s->f->size) continue;
        int hit = i == n && tags[0] == '*';                                                       /* the required feature goes with the first stage */
        for (const char *t = tags[0] == '*' ? tags + 1 : tags; *t && !hit; t += 4) hit = !memcmp(s->f->data + r, t, 4);
        if (!hit) continue;
        const tu32 ft = off16(s, fl, r + 4), k = ft ? t_u16(s->f, ft + 2) : 0;
        for (tu32 j = 0; j < k; j++) { const tu32 li = t_u16(s->f, ft + 4 + 2 * j); if (li < nl && li < 4096) { want[li >> 3] |= (tu8)(1 << (li & 7)); any = 1; } }
    }
    for (tu32 li = 0; any && li < nl && li < 4096; li++) if (want[li >> 3] >> (li & 7) & 1) run_lookup(s, li);
    return any;
}

/* ==== characters =============================================================================== */
int shape_script(tu32 c)
{
    if (c < 0x41) return -1;
    if (c < 0x250) return (c | 32) >= 'a' && (c | 32) <= 'z' ? SHAPE_LATIN : c >= 0xC0 && c != 0xD7 && c != 0xF7 ? SHAPE_LATIN : -1;
    if (c < 0x300) return c < 0x2B0 ? SHAPE_LATIN : -1;
    if (uc_combining(c)) return (c >= 0x591 && c < 0x5C8) || c == 0xFB1E ? SHAPE_HEBREW : -1;
    if (c < 0x530 || (c >= 0x1E00 && c < 0x2000)) return SHAPE_LATIN;                            /* Greek and Cyrillic: shaped alike (their own tag below) */
    if ((c >= 0x590 && c < 0x600) || (c >= 0xFB1D && c < 0xFB50)) return SHAPE_HEBREW;
    if ((c >= 0x600 && c < 0x700) || (c >= 0x750 && c < 0x780) || (c >= 0x860 && c < 0x900) || (c >= 0xFB50 && c < 0xFE00) || (c >= 0xFE70 && c < 0xFEFF))
        return c == 0x60C || c == 0x61B || c == 0x61F || c == 0x640 || (c >= 0x660 && c <= 0x669) ? -1 : SHAPE_ARABIC;
    if ((c >= 0x2000 && c < 0x2C00) || c >= 0x3000) return -1;
    return SHAPE_OTHER;
}
static int ignorable(tu32 c)
{
    if (c == 0x200D) return K_ZWJ;
    if (c == 0x200C) return K_ZWNJ;
    if (c == 0xAD || c == 0x34F || c == 0x61C || (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF) return K_IGNORE;
    return K_NORMAL;
}
/* the order marks are sorted in: canonical, but with Arabic shadda before the vowels and Hebrew
 * points in the order fonts expect */
static int order_ccc(tu32 cp)
{
    static const tu8 m[27] = { 22, 15, 16, 17, 23, 18, 19, 20, 21, 14, 24, 12, 25, 13, 10, 11, 26, 28, 29, 30, 31, 32, 33, 27, 34, 35, 36 };
    const int c = uc_combining(cp);
    return c == 255 ? 0 : c >= 10 && c <= 36 ? m[c - 10] : c;
}

/* Hebrew letters with points that Unicode has but never composes: used where the font places no marks */
static tu32 hebrew_form(tu32 a, tu32 b)
{
    static const tu16 t[][3] = { { 0x5D9, 0x5B4, 0xFB1D }, { 0x5F2, 0x5B7, 0xFB1F }, { 0x5D0, 0x5B7, 0xFB2E }, { 0x5D0, 0x5B8, 0xFB2F }, { 0x5D5, 0x5B9, 0xFB4B },
        { 0x5D1, 0x5BF, 0xFB4C }, { 0x5DB, 0x5BF, 0xFB4D }, { 0x5E4, 0x5BF, 0xFB4E }, { 0x5E9, 0x5C1, 0xFB2A }, { 0x5E9, 0x5C2, 0xFB2B },
        { 0xFB49, 0x5C1, 0xFB2C }, { 0xFB49, 0x5C2, 0xFB2D }, { 0xFB2A, 0x5BC, 0xFB2C }, { 0xFB2B, 0x5BC, 0xFB2D } };
    if (b == 0x5BC && a >= 0x5D0 && a <= 0x5EA)                                       /* dagesh: a block in letter order, some missing */
        return a == 0x5D7 || a == 0x5DD || a == 0x5DF || a == 0x5E2 || a == 0x5E5 ? 0 : 0xFB30 + (a - 0x5D0);
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (t[i][0] == a && t[i][1] == b) return t[i][2];
    return 0;
}
static int has_feature(sh *s, tu32 table, const char *script, const char *tag)
{
    s->table = table;
    const tu32 ls = langsys(s, script), fl = off16(s, table, table + 6), n = ls && fl ? t_u16(s->f, ls + 4) : 0;
    for (tu32 i = 0; i < n; i++) { const tu32 r = fl + 2 + 6 * t_u16(s->f, ls + 6 + 2 * i); if (r + 4 <= s->f->size && !memcmp(s->f->data + r, tag, 4)) return 1; }
    return 0;
}

int shape_run(const ttf_face *f, const tu32 *cps, int n, int script, int flags, shape_glyph *out, int max)
{
    if (n <= 0) return 0;
    sh S, *s = &S;
    memset(s, 0, sizeof *s);
    s->f = f; s->rtl = flags & SHAPE_RTL; s->budget = 20000 + 400 * n;
    s->cap = 2 * n + 32 > max + 32 ? 2 * n + 32 : max + 32;
    if (!(s->g = TTF_ALLOC(sizeof(sg) * (unsigned long long)s->cap))) return -1;
    /* GDEF */
    if (f->gdef) {
        s->gdef = f->gdef;
        s->cdef = off16(s, s->gdef, s->gdef + 4); s->mdef = off16(s, s->gdef, s->gdef + 10);
        if (t_u32(f, s->gdef) >= 0x00010002) s->msets = off16(s, s->gdef, s->gdef + 12);
        if (s->cdef && t_u16(f, s->cdef + 2) == 0 && t_u16(f, s->cdef) == 2) s->cdef = 0;
    }
    /* characters to glyphs: marks in order, composed with their base where the font has the character, taken apart where it has not */
    int k = 0;
    for (int i = 0; i < n; i++) {
        tu32 c = cps[i], a, b;
        if (s->rtl) { const tu32 m = bidi_mirror(c); if (m != c && ttf_glyph(f, m)) c = m; }
        if (!ttf_glyph(f, c) && uc_decompose(c, &a, &b) && ttf_glyph(f, a) && ttf_glyph(f, b) && k + 2 < s->cap) {
            memset(&s->g[k], 0, sizeof(sg)); s->g[k].cp = a; s->g[k++].cl = i;
            c = b;
        }
        if (k >= s->cap) break;
        memset(&s->g[k], 0, sizeof(sg)); s->g[k].cp = c; s->g[k++].cl = i;
    }
    s->n = k;
    for (int i = 0; i < s->n; i++) { sg *g = &s->g[i]; const int c = uc_combining(g->cp); g->ccc = (tu8)c; g->cls = c ? 3 : 0; g->kind = (tu8)ignorable(g->cp); }
    for (int i = 1; i < s->n; i++) if (s->g[i].cls == 3 || s->g[i].kind == K_ZWJ) s->g[i].cl = s->g[i - 1].cl;      /* a base and its marks: one cluster */
    for (int i = 0; i < s->n; i++) {                                                                        /* canonical order */
        const int o = order_ccc(s->g[i].cp);
        if (!o) continue;
        int j = i;
        for (; j > 0 && order_ccc(s->g[j - 1].cp) > o; j--) { }
        if (j != i) { const sg t = s->g[i]; memmove(s->g + j + 1, s->g + j, sizeof(sg) * (unsigned long long)(i - j)); s->g[j] = t; }
    }
    int marks_placed = 0;                                                                                      /* does GPOS place this script's marks? */
    if (f->gpos && script == SHAPE_HEBREW) marks_placed = has_feature(s, f->gpos, "hebr", "mark");
    for (int i = 0, st = -1; i < s->n; i++) {                                                             /* compose */
            const int o = order_ccc(s->g[i].cp);
            if (st >= 0 && s->g[i].cls == 3 && (i == st + 1 || order_ccc(s->g[i - 1].cp) < o)) {
                tu32 c = uc_compose(s->g[st].cp, s->g[i].cp);
                if (!c && script == SHAPE_HEBREW && !marks_placed) c = hebrew_form(s->g[st].cp, s->g[i].cp);
                if (c && ttf_glyph(f, c)) {
                    s->g[st].cp = c; merge_clusters(s, st, i + 1); resize(s, i, 1, 0); i--;
                    continue;
                }
            }
            if (s->g[i].cls != 3) st = i;
        }
    /* joining forms */
    if (script == SHAPE_ARABIC) {
        int prev = -1, pj = 0;                                                                                  /* the last character that is not transparent */
        for (int i = 0; i < s->n; i++) {
            const int j = uc_joining(s->g[i].cp);
            if (j == 5) continue;
            const int joins_prev = (j == 1 || j == 3 || j == 4) && prev >= 0 && (pj == 2 || pj == 3 || pj == 4);
            s->g[i].form = j == 0 && !(s->g[i].cp >= 0x600 && s->g[i].cp < 0x900) ? F_NONE : joins_prev ? F_FINA : F_ISOL;
            if (j == 0) s->g[i].form = F_NONE;
            if (joins_prev) { sg *p = &s->g[prev]; if (p->form == F_ISOL) p->form = F_INIT; else if (p->form == F_FINA) p->form = F_MEDI; }
            prev = i; pj = j;
        }
        for (int i = 0; i < s->n; i++) { const int j = uc_joining(s->g[i].cp); if (j == 4) s->g[i].form = F_NONE; }
    }
    for (int i = 0; i < s->n; i++) { sg *g = &s->g[i]; const int m = g->cls == 3; set_gid(s, g, ttf_glyph(f, g->cp), m ? 3 : 1); if (g->kind != K_NORMAL && !s->cdef) g->cls = 0; }

    static const char *const tag[4] = { "latn", "arab", "hebr", "DFLT" };
    const char *stag = tag[script & 3];
    if (script == SHAPE_LATIN) for (int i = 0; i < n; i++) if (shape_script(cps[i]) == SHAPE_LATIN) { if ((cps[i] >= 0x370 && cps[i] < 0x400) || (cps[i] >= 0x1F00 && cps[i] < 0x2000)) stag = "grek"; else if (cps[i] >= 0x400 && cps[i] < 0x530) stag = "cyrl"; break; }
    const int full = flags & SHAPE_ALL || script == SHAPE_ARABIC;
    if (f->gsub) {
        s->table = f->gsub; s->lookups = off16(s, s->table, s->table + 8);
        const tu32 ls = s->lookups ? langsys(s, stag) : 0;
        s->manual_zwj = script == SHAPE_ARABIC;
        run_features(s, ls, script == SHAPE_ARABIC ? "*ccmplocl" : full ? "*ccmploclrligcaltcligligarclt" : "*ccmploclrlig");
        if (script == SHAPE_ARABIC) {
            static const struct { char t[5]; tu8 form; } ft[7] = { { "isol", F_ISOL }, { "fina", F_FINA }, { "fin2", F_FIN2 }, { "fin3", F_FIN3 }, { "medi", F_MEDI }, { "med2", F_MED2 }, { "init", F_INIT } };
            for (int i = 0; i < 7; i++) { s->form = ft[i].form; run_features(s, ls, ft[i].t); }
            s->form = 0;
            run_features(s, ls, "rlig");
            run_features(s, ls, "calt");
            run_features(s, ls, "rcltligacligmset");
        }
    }
    /* advances */
    for (int i = 0; i < s->n; i++) { int a, l; ttf_hmetrics(f, s->g[i].gid, &a, &l); s->g[i].adv = a; s->g[i].x = s->g[i].y = 0; s->g[i].chain = 0; s->g[i].cursive = 0; }
    int placed = 0, kerned = 0;
    s->gpos = 1; s->manual_zwj = 0;
    if (f->gpos) {
        s->table = f->gpos; s->lookups = off16(s, s->table, s->table + 8);
        const tu32 ls = s->lookups ? langsys(s, stag) : 0;
        /* is there a kern feature? (else the kern table counts) */
        const tu32 fl = off16(s, s->table, s->table + 6), nf = ls ? t_u16(f, ls + 4) : 0;
        for (tu32 i = 0; i < nf && fl; i++) { const tu32 r = fl + 2 + 6 * t_u16(f, ls + 6 + 2 * i); if (r + 4 <= f->size) { if (!memcmp(f->data + r, "kern", 4)) kerned = 1; if (!memcmp(f->data + r, "mark", 4)) placed = 1; } }
        run_features(s, ls, full || script == SHAPE_HEBREW ? "*markmkmkcurskerndistabvmblwm" : "*markmkmkabvmblwm");
    }
    if (!kerned && f->kern && full)
        for (int i = 0; i + 1 < s->n; i++) {
            int j = i + 1;
            while (j < s->n && (s->g[j].cls == 3 || s->g[j].kind != K_NORMAL)) j++;                                    /* over marks */
            if (s->g[i].cls == 3 || j >= s->n) continue;
            /* pairs are in visual order; the kerning is shared between the two glyphs, as it moves the gap */
            const int v = s->rtl ? ttf_kerning(f, s->g[j].gid, s->g[i].gid) : ttf_kerning(f, s->g[i].gid, s->g[j].gid);
            if (!v) continue;
            const int v1 = v >> 1, v2 = v - v1;
            s->g[i].adv += v1; s->g[j].adv += v2; s->g[j].x += v2;
        }
    for (int i = 0; i < s->n; i++) if (s->g[i].cls == 3) s->g[i].adv = 0;                                               /* marks take no room */
    /* attached glyphs follow their parents */
    for (int i = 0; i < s->n; i++) {
        /* resolve chains from the root down: depth by repeated walking, bounded */
        int st[64], d = 0, j = i;
        while (s->g[j].chain && d < 64) { st[d++] = j; const int p = j + s->g[j].chain; if (p < 0 || p >= s->n) { s->g[j].chain = 0; d--; break; } j = p; }
        while (d--) {
            const int q = st[d], p = q + s->g[q].chain;
            sg *g = &s->g[q];
            g->chain = 0;
            g->y += s->g[p].y;
            if (g->cursive) continue;
            g->x += s->g[p].x;
            if (s->rtl) { if (p < q) for (int m = p + 1; m <= q; m++) g->x += s->g[m].adv; else for (int m = q + 1; m <= p; m++) g->x -= s->g[m].adv; }
            else { if (p < q) for (int m = p; m < q; m++) g->x -= s->g[m].adv; else for (int m = q; m < p; m++) g->x += s->g[m].adv; }
        }
    }
    /* fonts that do not place marks: centred over (or under) the base */
    if (!placed)
        for (int i = 0, base = -1; i < s->n; i++) {
            sg *g = &s->g[i];
            if (g->cls != 3) { if (g->kind == K_NORMAL) base = i; continue; }
            if (base < 0 || !g->gid) continue;
            tu32 o, l, o2, l2;
            if (!glyph_range(f, g->gid, &o, &l) || !glyph_range(f, s->g[base].gid, &o2, &l2)) continue;
            const int mx0 = t_s16(f, o + 2), my0 = t_s16(f, o + 4), mx1 = t_s16(f, o + 6), my1 = t_s16(f, o + 8);
            const int bx0 = t_s16(f, o2 + 2), by0 = t_s16(f, o2 + 4), bx1 = t_s16(f, o2 + 6), by1 = t_s16(f, o2 + 8), gap = f->upem / 16;
            int dx = (bx0 + bx1) / 2 - (mx0 + mx1) / 2, dy = 0;
            const int c = g->ccc;
            if ((c == 230 || (c >= 27 && c <= 35 && c != 29 && c != 32)) && my0 < by1 + gap) dy = by1 + gap - my0;           /* above, if it would touch */
            else if ((c == 220 || c == 29 || c == 32) && my1 > by0 - gap) dy = by0 - gap - my1;
            if (!s->rtl) for (int m = base; m < i; m++) dx -= s->g[m].adv; else for (int m = base + 1; m <= i; m++) dx += s->g[m].adv;
            g->x = dx; g->y = dy;
        }
    /* what has no shape disappears */
    int no = 0;
    const tu32 space = ttf_glyph(f, ' ');
    for (int i = 0; i < s->n; i++) {
        const sg *g = &s->g[s->rtl ? s->n - 1 - i : i];
        if (no >= max) { no = -1; break; }
        out[no].gid = g->gid; out[no].cluster = g->cl; out[no].adv = g->adv; out[no].x = g->x; out[no].y = g->y;
        if (g->kind != K_NORMAL) { out[no].gid = space; out[no].adv = out[no].x = out[no].y = 0; }
        no++;
    }
    TTF_FREE(s->g);
    return no;
}
