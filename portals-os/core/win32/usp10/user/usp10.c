/*
 * usp10.c - Uniscribe (usp10.dll) inside portals.dll: the classic functions,
 * ScriptItemize / ScriptLayout / ScriptShape / ScriptPlace / ScriptTextOut and
 * the ScriptString* ones, on the kernel's text layout (NR_TextLayout:
 * win32/gui/kernel/textlay.h - bidirectional algorithm, OpenType shaping).
 *
 * What to know:
 *   - ScriptShape uses the face selected into the DC only, as on Windows: a
 *     character it lacks gives USP_E_SCRIPT_NOT_IN_FONT. ScriptString* falls
 *     back to other faces like TextOut.
 *   - ScriptPlace gets glyphs but not their text, so the positions found while
 *     shaping are kept in the SCRIPT_CACHE (the last 32 runs); glyphs that were
 *     not shaped with this cache get their plain advances.
 *   - No scripts that need reordering (Indic, Khmer...); no OpenType variants
 *     (Script*OpenType, ScriptGetFont*Tags); ScriptBreak finds spaces and CJK
 *     characters, no dictionary breaking.
 */
#include "../../gui/user/u.h"

typedef LONG HRESULT;
#define E_INVALIDARG_ ((HRESULT)0x80070057)
#define E_OUTOFMEMORY_ ((HRESULT)0x8007000E)
#define E_PENDING_ ((HRESULT)0x8000000A)
#define E_NOTIMPL_ ((HRESULT)0x80004001)
#define E_FAIL_ ((HRESULT)0x80004005)
#define USP_E_SCRIPT_NOT_IN_FONT_ ((HRESULT)0x80040200)

typedef struct { DWORD lang : 16, context_digits : 1, pre_dir : 1, post_dir : 1, link_before : 1, link_after : 1, neutral_override : 1, numeric_override : 1,
                 legacy_bidi : 1, merge_neutral : 1, standard_bidi : 1, res : 6; } SCRIPT_CONTROL;
typedef struct { u16 level : 5, override : 1, no_swap : 1, char_shape : 1, digit_subst : 1, no_ligate : 1, zwg : 1, arabic_num : 1, gcp : 1, res : 1, engine : 2; } SCRIPT_STATE;
typedef struct { u16 script : 10, rtl : 1, layout_rtl : 1, link_before : 1, link_after : 1, logical : 1, no_glyphs : 1; SCRIPT_STATE s; } SCRIPT_ANALYSIS;
typedef struct { int pos; SCRIPT_ANALYSIS a; } SCRIPT_ITEM;
typedef struct { u16 just : 4, start : 1, diacritic : 1, zero : 1, res : 1, shape_res : 8; } SCRIPT_VISATTR;
typedef struct { u8 soft_break : 1, white : 1, char_stop : 1, word_stop : 1, invalid : 1, res : 3; } SCRIPT_LOGATTR;
typedef struct { LONG du, dv; } GOFFSET;
typedef struct { int a; UINT b; int c; } ABC;
typedef struct { DWORD lang : 16, numeric : 1, complex : 1, word_breaking : 1, caret_info : 1, charset : 8, control : 1, pua : 1, char_justify : 1, invalid_glyph : 1;
                 DWORD invalid_logattr : 1, cdm : 1, ambiguous : 1, varies : 1, reject : 1, res : 27; } SCRIPT_PROPERTIES;
typedef struct { int cb; u16 blank, def, invalid, kashida; int kashida_w; } SCRIPT_FONTPROPERTIES;
typedef struct { DWORD national : 16, traditional : 16; DWORD subst : 8, res0 : 24; DWORD res1; } SCRIPT_DIGITSUBSTITUTE;
_Static_assert(sizeof(SCRIPT_ANALYSIS) == 4 && sizeof(SCRIPT_ITEM) == 8 && sizeof(SCRIPT_VISATTR) == 2 && sizeof(SCRIPT_LOGATTR) == 1 && sizeof(SCRIPT_PROPERTIES) == 8, "usp10 structures");

/* ---- scripts (eScript) ---- */
enum { SC_UNDEFINED, SC_CONTROL, SC_COMMON, SC_LATIN, SC_DIGITS, SC_ARABIC, SC_ARABIC_DIGITS, SC_HEBREW, SC_OTHER, SC_COUNT };
static const SCRIPT_PROPERTIES props[SC_COUNT] = {
    { .ambiguous = 1 }, { .control = 1, .ambiguous = 1 }, { .ambiguous = 1 }, { .lang = 9, .ambiguous = 1 }, { .lang = 9, .numeric = 1, .ambiguous = 1 },
    { .lang = 1, .complex = 1, .caret_info = 1, .charset = 178, .varies = 1 }, { .lang = 1, .numeric = 1, .complex = 1, .charset = 178 },
    { .lang = 13, .complex = 1, .caret_info = 1, .charset = 177, .varies = 1 }, { .ambiguous = 1 },
};
static const SCRIPT_PROPERTIES *const prop_list[SC_COUNT] = { &props[0], &props[1], &props[2], &props[3], &props[4], &props[5], &props[6], &props[7], &props[8] };
static HRESULT WINAPI ScriptGetProperties(const SCRIPT_PROPERTIES *const **pp, int *n)
{
    if (!pp && !n) return E_INVALIDARG_;
    if (pp) *pp = prop_list;
    if (n) *n = SC_COUNT;
    return 0;
}
static int is_mark(u32 c)
{
    return (c >= 0x300 && c < 0x370) || (c >= 0x483 && c < 0x48A) || (c >= 0x591 && c < 0x5BE) || c == 0x5BF || c == 0x5C1 || c == 0x5C2 || c == 0x5C4 || c == 0x5C5 || c == 0x5C7 ||
           (c >= 0x610 && c < 0x61B) || (c >= 0x64B && c < 0x660) || c == 0x670 || (c >= 0x6D6 && c < 0x6DD) || (c >= 0x6DF && c < 0x6E5) || c == 0x6E7 || c == 0x6E8 || (c >= 0x6EA && c < 0x6EE) ||
           (c >= 0x1AB0 && c < 0x1B00) || (c >= 0x1DC0 && c < 0x1E00) || (c >= 0x20D0 && c < 0x2100) || c == 0xFB1E || (c >= 0xFE00 && c < 0xFE10) || (c >= 0xFE20 && c < 0xFE30) || (c >= 0xDC00 && c < 0xE000);
}
static int is_white(u32 c) { return c == ' ' || (c >= 9 && c <= 13) || (c >= 0x2000 && c <= 0x200A && c != 0x2007) || c == 0x3000; }
static int is_cjk(u32 c) { return (c >= 0x2E80 && c < 0xA000) || (c >= 0xAC00 && c < 0xD7B0) || (c >= 0xF900 && c < 0xFB00) || (c >= 0xFF00 && c < 0xFFF0); }

static HRESULT WINAPI ScriptIsComplex(const wchar *s, int n, DWORD flags)
{
    if (!s || n <= 0) return 1;
    if ((flags & 1) && w32_text_complex(s, n)) return 0;                                      /* SIC_COMPLEX */
    for (int i = 0; i < n; i++) {
        if ((flags & 2) && s[i] >= '0' && s[i] <= '9') return 0;                              /* SIC_ASCIIDIGIT */
        if ((flags & 4) && (s[i] < 'A' || (s[i] > 'Z' && s[i] < 'a') || (s[i] > 'z' && s[i] < 0xC0))) return 0;         /* SIC_NEUTRAL */
    }
    return 1;
}

/* ---- items ---- */
static HRESULT WINAPI ScriptItemize(const wchar *s, int n, int max, const SCRIPT_CONTROL *ctl, const SCRIPT_STATE *st, SCRIPT_ITEM *items, int *count)
{
    if (!s || n <= 0 || max < 2 || !items) return E_INVALIDARG_;
    if (n > 8192) return E_INVALIDARG_;
    u8 *lev = proc_alloc((size_t)n * 2);
    if (!lev) return E_OUTOFMEMORY_;
    u8 *sc = lev + n;
    const int bidi = ctl && st, base = bidi ? st->level : 0;
    tl_args a = { .s = s, .n = n, .flags = base & 1 ? TL_RTL : 0, .out = lev };
    if (!SYS(NtTextLayout, TL_LEVELS, &a)) { proc_free(lev); return E_OUTOFMEMORY_; }
    int k = 0, cur = -1, curlev = -1;
    HRESULT hr = 0;
    static const u8 map[5] = { SC_COMMON, SC_LATIN, SC_ARABIC, SC_HEBREW, SC_OTHER };          /* SHAPE_* + 1 */
    for (int i = 0; i < n; i++) {
        const u32 c = s[i];
        int v = c < 32 ? SC_CONTROL : c >= '0' && c <= '9' ? SC_DIGITS : c >= 0x660 && c <= 0x669 ? SC_ARABIC_DIGITS : map[sc[i] < 5 ? sc[i] : 0];
        int l = !bidi ? (v == SC_ARABIC || v == SC_HEBREW || (v == SC_COMMON && curlev == 1)) : st->override ? base : lev[i] + (base & ~1);
        if (cur >= 0 && v == SC_COMMON && cur != SC_CONTROL && l == curlev) v = cur;                /* spaces and punctuation go with what is before */
        if (is_mark(c) && cur >= 0) { v = cur; l = curlev; }
        if (cur == SC_COMMON && v != SC_CONTROL && l == curlev && k == 1 && v != cur) { items[0].a.script = (u16)v; cur = v; }    /* leading ones with what follows */
        if (v == cur && l == curlev) continue;
        if (k + 1 >= max) { hr = E_OUTOFMEMORY_; break; }
        memset(&items[k], 0, sizeof items[k]);
        items[k].pos = i;
        items[k].a.script = (u16)v;
        items[k].a.rtl = items[k].a.layout_rtl = l & 1;
        if (st) items[k].a.s = *st;
        items[k].a.s.level = (u16)(l & 31);
        items[k].a.link_before = i == 0 && ctl && ctl->link_before;
        k++;
        cur = v; curlev = l;
    }
    if (!hr) {
        items[k - 1].a.link_after = ctl && ctl->link_after;
        memset(&items[k], 0, sizeof items[k]);                                                /* the end */
        items[k].pos = n;
        if (count) *count = k;
    }
    proc_free(lev);
    return hr;
}
static HRESULT WINAPI ScriptLayout(int n, const u8 *lev, int *v2l, int *l2v)                       /* rule L2 */
{
    if (n <= 0 || !lev || (!v2l && !l2v)) return E_INVALIDARG_;
    int *o = v2l ? v2l : proc_alloc((size_t)n * 4), hi = 0, lo = 255;
    if (!o) return E_OUTOFMEMORY_;
    for (int i = 0; i < n; i++) { o[i] = i; if (lev[i] > hi) hi = lev[i]; if ((lev[i] & 1) && lev[i] < lo) lo = lev[i]; }
    for (int l = hi; l >= lo && l > 0; l--)
        for (int i = 0; i < n; i++) {                                                         /* order o is a permutation: runs of levels >= l in it */
            if (lev[o[i]] < l) continue;
            int j = i;
            while (j + 1 < n && lev[o[j + 1]] >= l) j++;
            for (int x = i, y = j; x < y; x++, y--) { const int t = o[x]; o[x] = o[y]; o[y] = t; }
            i = j;
        }
    if (l2v) for (int i = 0; i < n; i++) l2v[o[i]] = i;
    if (!v2l) proc_free(o);
    return 0;
}

/* ---- the cache: the positions of the last runs shaped with this font ---- */
typedef struct { int n; u16 *g; int *v; } shaped;                                                /* v: advance, x, y per glyph */
typedef struct { u32 magic; int next; shaped r[32]; } cache;
#define CACHE_MAGIC 0x63707375u
static cache *cache_of(void **psc)
{
    if (!psc) return NULL;
    if (!*psc) { cache *c = proc_alloc(sizeof *c); if (!c) return NULL; memset(c, 0, sizeof *c); c->magic = CACHE_MAGIC; *psc = c; }
    cache *c = *psc;
    return c->magic == CACHE_MAGIC ? c : NULL;
}
static HRESULT WINAPI ScriptFreeCache(void **psc)
{
    if (!psc) return E_INVALIDARG_;
    cache *c = *psc;
    *psc = NULL;
    if (c && c->magic == CACHE_MAGIC) { for (int i = 0; i < 32; i++) proc_free(c->r[i].g); c->magic = 0; proc_free(c); }
    return 0;
}

static int shape_of(const SCRIPT_ANALYSIS *a) { return a->script == SC_ARABIC || a->script == SC_ARABIC_DIGITS ? 1 : a->script == SC_HEBREW ? 2 : a->script == SC_OTHER ? 3 : 0; }   /* SHAPE_* */
static HRESULT WINAPI ScriptShape(HDC dc, void **psc, const wchar *s, int n, int max, SCRIPT_ANALYSIS *a, u16 *g, u16 *clust, SCRIPT_VISATTR *va, int *count)
{
    if (!psc || !s || n <= 0 || !a || !g || !count) return E_INVALIDARG_;
    if (n > 8192) return E_INVALIDARG_;
    if (max < n) return E_OUTOFMEMORY_;
    if (!dc) return E_PENDING_;
    cache *c = cache_of(psc);
    if (!c) return E_OUTOFMEMORY_;
    tl_glyph *q = proc_alloc(sizeof *q * (size_t)max);
    if (!q) return E_OUTOFMEMORY_;
    const int rtl = a->rtl, flip = rtl && a->logical;
    int m;
    if (a->script == SC_CONTROL) {                                                              /* tabs, line ends: blanks without width */
        u16 blank = 0;
        const wchar sp = ' ';
        tl_args x = { .hdc = dc, .s = &sp, .n = 1, .out = &blank };
        SYS(NtTextLayout, TL_GIDX, &x);
        memset(q, 0, sizeof *q * (size_t)n);
        for (int i = 0; i < n; i++) { q[i].gid = blank; q[i].flags = 2; q[i].cluster = rtl ? n - 1 - i : i; }
        m = n;
    } else {
        tl_args x = { .hdc = dc, .s = s, .n = n, .flags = (rtl ? TL_RTL : 0) | (a->script == SC_UNDEFINED ? TL_NOTDEF : 0), .script = shape_of(a), .max = max, .out = q };
        const u64 r = SYS(NtTextLayout, TL_SHAPE, &x);
        if (r < 2) { proc_free(q); return r == 1 ? USP_E_SCRIPT_NOT_IN_FONT_ : E_OUTOFMEMORY_; }
        m = (int)(r - 2);
    }
    shaped *k = &c->r[c->next++ & 31];
    proc_free(k->g);
    k->n = 0;
    k->g = proc_alloc((size_t)m * 14 + 8);
    if (k->g) { k->v = (int *)(void *)((u8 *)k->g + (((size_t)m * 2 + 3) & ~(size_t)3)); k->n = m; }
    for (int i = 0; i < m; i++) {
        const tl_glyph *t = &q[flip ? m - 1 - i : i];
        g[i] = t->gid;
        if (k->g) { k->g[i] = t->gid; k->v[3 * i] = t->adv; k->v[3 * i + 1] = t->x; k->v[3 * i + 2] = t->y; }
    }
    for (int i = 0; va && i < m; i++) {
        const int j = flip ? m - 1 - i : i;                                                       /* q is in visual order: a cluster begins at its right end if right to left */
        memset(&va[i], 0, sizeof va[i]);
        va[i].start = rtl ? j == m - 1 || q[j + 1].cluster != q[j].cluster : j == 0 || q[j - 1].cluster != q[j].cluster;
        va[i].diacritic = q[j].flags & 1; va[i].zero = (q[j].flags & 3) != 0;
        const u32 ch = s[q[j].cluster < n ? q[j].cluster : 0];
        va[i].just = va[i].zero ? 0 : ch == ' ' ? 4 : rtl && a->script == SC_ARABIC ? 1 : 2;           /* SCRIPT_JUSTIFY_BLANK, _ARABIC_BLANK..., _CHARACTER */
    }
    if (clust) {
        for (int i = 0; i < n; i++) clust[i] = 0xFFFF;
        for (int j = 0; j < m; j++) {
            const int cl = q[j].cluster, at = flip ? m - 1 - j : j;
            if (cl >= n) continue;
            if (clust[cl] == 0xFFFF || (rtl && !flip)) clust[cl] = (u16)at;                          /* left to right: the first glyph; right to left: the rightmost */
            else if (flip && at < clust[cl]) clust[cl] = (u16)at;
        }
        u16 last = (u16)(rtl && !flip ? m - 1 : 0);
        for (int i = 0; i < n; i++) { if (clust[i] == 0xFFFF) clust[i] = last; last = clust[i]; }
    }
    proc_free(q);
    *count = m;
    return 0;
}
static HRESULT WINAPI ScriptPlace(HDC dc, void **psc, const u16 *g, int n, const SCRIPT_VISATTR *va, SCRIPT_ANALYSIS *a, int *adv, GOFFSET *off, ABC *abc)
{
    if (!psc || !g || n < 0 || !va || !a) return E_INVALIDARG_;
    cache *c = cache_of(psc);
    if (!c) return E_OUTOFMEMORY_;
    const shaped *k = NULL;
    for (int i = 0; i < 32 && !k; i++) { const shaped *t = &c->r[(c->next - 1 - i) & 31]; if (t->g && t->n == n && !memcmp(t->g, g, (size_t)n * 2)) k = t; }
    int *plain = NULL, w = 0;
    if (!k && n) {
        if (!dc) return E_PENDING_;
        if (!(plain = proc_alloc((size_t)n * 4))) return E_OUTOFMEMORY_;
        tl_args x = { .hdc = dc, .s = g, .n = n, .out = plain };
        if (!SYS(NtTextLayout, TL_GADV, &x)) { proc_free(plain); return E_FAIL_; }
    }
    for (int i = 0; i < n; i++) {
        const int v = k ? k->v[3 * i] : va[i].zero || va[i].diacritic ? 0 : plain[i];
        if (adv) adv[i] = v;
        if (off) { off[i].du = k ? k->v[3 * i + 1] : 0; off[i].dv = k ? k->v[3 * i + 2] : 0; }
        w += v;
    }
    if (abc) { abc->a = 0; abc->b = (UINT)w; abc->c = 0; }
    proc_free(plain);
    return 0;
}
static HRESULT WINAPI ScriptTextOut(HDC dc, void **psc, int x, int y, UINT opts, const RECT *rc, const SCRIPT_ANALYSIS *a, const wchar *res, int res2,
                                    const u16 *g, int n, const int *adv, const int *just, const GOFFSET *off)
{
    (void)res; (void)res2;
    if (!dc || !psc || !a || !g || !adv || n < 0) return E_INVALIDARG_;
    const int *w = just ? just : adv;
    tl_args t = { .hdc = dc, .s = g, .n = n, .x = x, .y = y, .opts = opts & 6, .rc = rc, .adv = w, .off = (const int *)off };
    void *tmp = NULL;
    if (a->rtl && a->logical && n > 1) {                                                          /* drawn from left to right */
        int *v = tmp = proc_alloc((size_t)n * 14);
        if (!v) return E_OUTOFMEMORY_;
        u16 *q = (u16 *)(void *)(v + 3 * n);
        for (int i = 0; i < n; i++) { const int j = n - 1 - i; v[i] = w[j]; v[n + 2 * i] = off ? off[j].du : 0; v[n + 2 * i + 1] = off ? off[j].dv : 0; q[i] = g[j]; }
        t.adv = v; t.off = v + n; t.s = q;
    }
    const u64 r = SYS(NtTextLayout, TL_GLYPHOUT, &t);
    proc_free(tmp);
    return r ? 0 : E_FAIL_;
}

/* ---- characters and positions in a run (x from its left edge) ---- */
typedef struct { int c0, c1, x0, w; } clus;                                                        /* characters [c0, c1), left edge, width */
static clus cluster_at(int cp, int nc, int ng, const u16 *lc, const int *adv, const SCRIPT_ANALYSIS *a)
{
    clus r = { cp, cp + 1, 0, 0 };
    while (r.c0 > 0 && lc[r.c0 - 1] == lc[cp]) r.c0--;
    while (r.c1 < nc && lc[r.c1] == lc[cp]) r.c1++;
    const int down = a->rtl && !a->logical;                                                    /* glyph indices fall while the text goes on */
    int g0 = lc[cp], g1 = r.c1 < nc ? lc[r.c1] : down ? -1 : ng;                               /* [g0, g1) or, falling, (g1, g0] */
    if (down) { const int t = g0 + 1; g0 = g1 + 1; g1 = t; }
    if (g0 < 0) g0 = 0;
    if (g1 > ng) g1 = ng;
    for (int i = 0; i < ng; i++) {
        const int left = a->rtl && a->logical ? i >= g1 : i < g0;
        if (i >= g0 && i < g1) r.w += adv[i]; else if (left) r.x0 += adv[i];
    }
    return r;
}
static HRESULT WINAPI ScriptCPtoX(int cp, BOOL trail, int nc, int ng, const u16 *lc, const SCRIPT_VISATTR *va, const int *adv, const SCRIPT_ANALYSIS *a, int *x)
{
    (void)va;
    if (!lc || !adv || !a || !x || nc < 0 || ng < 0) return E_INVALIDARG_;
    int total = 0;
    for (int i = 0; i < ng; i++) total += adv[i];
    if (cp < 0 || !nc) { *x = a->rtl ? total : 0; return 0; }
    if (cp >= nc) { *x = a->rtl ? 0 : total; return 0; }
    const clus c = cluster_at(cp, nc, ng, lc, adv, a);
    const int k = c.w * (cp - c.c0 + (trail != 0)) / (c.c1 - c.c0);
    *x = a->rtl ? c.x0 + c.w - k : c.x0 + k;
    return 0;
}
static HRESULT WINAPI ScriptXtoCP(int x, int nc, int ng, const u16 *lc, const SCRIPT_VISATTR *va, const int *adv, const SCRIPT_ANALYSIS *a, int *cp, int *trail)
{
    (void)va;
    if (!lc || !adv || !a || !cp || !trail || nc < 0 || ng < 0) return E_INVALIDARG_;
    int total = 0;
    for (int i = 0; i < ng; i++) total += adv[i];
    if (x < 0 || x >= total) {                                                                  /* outside: before the first or after the last character */
        const int before = (x < 0) != (a->rtl != 0);
        *cp = before ? -1 : nc; *trail = before;
        return 0;
    }
    for (int i = 0; i < nc; ) {
        const clus c = cluster_at(i, nc, ng, lc, adv, a);
        if (x >= c.x0 && x < c.x0 + c.w) {
            const int n = c.c1 - c.c0, d = a->rtl ? c.x0 + c.w - 1 - x : x - c.x0;
            int k = 0;
            while (k + 1 < n && d >= c.w * (k + 1) / n) k++;                                      /* the edges ScriptCPtoX gives */
            const int e0 = c.w * k / n, e1 = c.w * (k + 1) / n;
            *cp = c.c0 + k; *trail = 2 * (d - e0) >= e1 - e0;
            return 0;
        }
        i = c.c1;
    }
    *cp = nc; *trail = 0;
    return 0;
}
static HRESULT WINAPI ScriptGetLogicalWidths(const SCRIPT_ANALYSIS *a, int nc, int ng, const int *adv, const u16 *lc, const SCRIPT_VISATTR *va, int *dx)
{
    (void)va;
    if (!a || !adv || !lc || !dx) return E_INVALIDARG_;
    for (int i = 0; i < nc; ) {
        const clus c = cluster_at(i, nc, ng, lc, adv, a);
        const int n = c.c1 - c.c0;
        for (int k = 0; k < n; k++) dx[c.c0 + k] = c.w * (k + 1) / n - c.w * k / n;
        i = c.c1;
    }
    return 0;
}
static HRESULT WINAPI ScriptApplyLogicalWidth(const int *dx, int nc, int ng, const u16 *lc, const SCRIPT_VISATTR *va, const int *adv, const SCRIPT_ANALYSIS *a, ABC *abc, int *just)
{
    if (!dx || !lc || !adv || !a || !just || !va) return E_INVALIDARG_;
    for (int i = 0; i < ng; i++) just[i] = adv[i];
    for (int i = 0; i < nc; ) {
        const clus c = cluster_at(i, nc, ng, lc, adv, a);
        int want = 0;
        for (int k = c.c0; k < c.c1; k++) want += dx[k];
        if (lc[c.c0] < ng) just[lc[c.c0]] += want - c.w;                                      /* the base glyph takes the difference */
        i = c.c1;
    }
    if (abc) { int w = 0; for (int i = 0; i < ng; i++) w += just[i]; abc->b = (UINT)(w - abc->a - abc->c); }
    return 0;
}
static HRESULT WINAPI ScriptJustify(const SCRIPT_VISATTR *va, const int *adv, int n, int dx, int kashida, int *just)
{
    (void)kashida;                                                                              /* (blanks only) */
    if (!va || !adv || !just || n <= 0) return E_INVALIDARG_;
    int k = 0;
    for (int p = 0; p < 2 && !k; p++) for (int i = 0; i < n; i++) k += p ? !va[i].zero : va[i].just == 4;
    int blanks = 0;
    for (int i = 0; i < n; i++) blanks += va[i].just == 4;
    for (int i = 0, seen = 0; i < n; i++) {
        just[i] = adv[i];
        if (k && (blanks ? va[i].just == 4 : !va[i].zero)) { just[i] += dx * (seen + 1) / k - dx * seen / k; seen++; }
    }
    return 0;
}
static HRESULT WINAPI ScriptBreak(const wchar *s, int n, const SCRIPT_ANALYSIS *a, SCRIPT_LOGATTR *la)
{
    (void)a;
    if (!s || n <= 0 || !la) return E_INVALIDARG_;
    for (int i = 0; i < n; i++) {
        memset(&la[i], 0, sizeof la[i]);
        la[i].white = is_white(s[i]);
        la[i].char_stop = !is_mark(s[i]) || i == 0;
        const int after = i > 0 && is_white(s[i - 1]) && !la[i].white;
        la[i].word_stop = i == 0 ? !la[i].white : after;
        la[i].soft_break = after || (i > 0 && !la[i].white && la[i].char_stop && (is_cjk(s[i]) || is_cjk(s[i - 1])));
    }
    return 0;
}

/* ---- the font ---- */
static HRESULT WINAPI ScriptGetCMap(HDC dc, void **psc, const wchar *s, int n, DWORD flags, u16 *out)
{
    if (!psc || !s || n < 0 || !out) return E_INVALIDARG_;
    if (!dc) return E_PENDING_;
    if (!cache_of(psc)) return E_OUTOFMEMORY_;
    (void)flags;
    tl_args x = { .hdc = dc, .s = s, .n = n, .out = out };
    if (n && !SYS(NtTextLayout, TL_GIDX, &x)) return E_FAIL_;
    for (int i = 0; i < n; i++) if (!out[i]) return 1;                                          /* S_FALSE: not all there */
    return 0;
}
static HRESULT WINAPI ScriptGetGlyphABCWidth(HDC dc, void **psc, u16 g, ABC *abc)
{
    if (!psc || !abc) return E_INVALIDARG_;
    if (!dc) return E_PENDING_;
    int w = 0;
    tl_args x = { .hdc = dc, .s = &g, .n = 1, .out = &w };
    if (!SYS(NtTextLayout, TL_GADV, &x)) return E_FAIL_;
    abc->a = 0; abc->b = (UINT)w; abc->c = 0;
    return 0;
}
static HRESULT WINAPI ScriptGetFontProperties(HDC dc, void **psc, SCRIPT_FONTPROPERTIES *p)
{
    if (!psc || !p || p->cb != (int)sizeof *p) return E_INVALIDARG_;
    if (!dc) return E_PENDING_;
    static const wchar t[2] = { ' ', 0x640 };
    u16 g[2] = { 0, 0 };
    tl_args x = { .hdc = dc, .s = t, .n = 2, .out = g };
    if (!SYS(NtTextLayout, TL_GIDX, &x)) return E_FAIL_;
    p->blank = g[0]; p->def = 0; p->invalid = 0; p->kashida = g[1] ? g[1] : 0xFFFF; p->kashida_w = 0;
    ABC a;
    if (g[1] && !ScriptGetGlyphABCWidth(dc, psc, g[1], &a)) p->kashida_w = (int)a.b;
    return 0;
}
static HRESULT WINAPI ScriptCacheGetHeight(HDC dc, void **psc, LONG *h)
{
    if (!psc || !h) return E_INVALIDARG_;
    if (!dc) return E_PENDING_;
    *h = pd_widths(dc)[95];
    return 0;
}
static HRESULT WINAPI ScriptRecordDigitSubstitution(DWORD lcid, SCRIPT_DIGITSUBSTITUTE *d)
{
    (void)lcid;
    if (!d) return E_INVALIDARG_;
    memset(d, 0, sizeof *d);
    d->national = d->traditional = 9; d->subst = 1;                                             /* SCRIPT_DIGITSUBSTITUTE_NONE */
    return 0;
}
static HRESULT WINAPI ScriptApplyDigitSubstitution(const SCRIPT_DIGITSUBSTITUTE *d, SCRIPT_CONTROL *c, SCRIPT_STATE *s)
{
    (void)d;
    if (!c || !s) return E_INVALIDARG_;
    c->lang = 9; c->context_digits = 0; s->digit_subst = 0;
    return 0;
}

/* ==== ScriptString*: a whole line, laid out like TextOut does ================================== */
typedef struct {
    u32 magic;
    HDC dc;
    int n, out, w, rtl, clip, clip_w;
    SIZE size;
    wchar *s;
    int *l;                                                                                      /* [0..n) left, [n..2n) right edges, [2n..3n) levels */
    int *dx;                                                                                     /* the caller's widths or NULL */
    SCRIPT_LOGATTR *la;
} str;
#define STR_MAGIC 0x72747375u
static str *str_of(void *p) { str *s = p; return s && s->magic == STR_MAGIC ? s : NULL; }

static HRESULT WINAPI ScriptStringFree(void **pp)
{
    if (!pp || !str_of(*pp)) return E_INVALIDARG_;
    str *s = *pp;
    s->magic = 0;
    proc_free(s);
    *pp = NULL;
    return 0;
}
static HRESULT WINAPI ScriptStringAnalyse(HDC dc, const void *text, int n, int glyphs, int charset, DWORD flags, int req, SCRIPT_CONTROL *ctl, SCRIPT_STATE *st,
                                          const int *dx, void *tabs, const u8 *cls, void **out)
{
    (void)glyphs; (void)ctl; (void)tabs; (void)cls;
    if (!dc || !text || n < 1 || n > 8192 || !out) return E_INVALIDARG_;
    str *s = proc_alloc(sizeof *s + (size_t)n * 20 + 16);
    if (!s) return E_OUTOFMEMORY_;
    memset(s, 0, sizeof *s);
    s->l = (int *)(void *)(s + 1); s->dx = dx ? s->l + 3 * n : NULL; s->s = (wchar *)(void *)(s->l + 4 * n); s->la = (SCRIPT_LOGATTR *)(void *)(s->s + n);
    for (int i = 0; i < n; i++) s->s[i] = flags & 1 ? '*' : charset == -1 ? ((const wchar *)text)[i] : ((const u8 *)text)[i];      /* SSA_PASSWORD; ANSI as Latin-1 */
    s->dc = dc; s->n = s->out = n;
    s->rtl = (flags & 0x100) != 0 || (st && (st->level & 1));                                       /* SSA_RTL */
    s->w = pd_layout(dc, s->s, n, s->rtl ? TL_RTL : 0, s->l);
    if (s->w < 0) {                                                                                 /* no TrueType font: from left to right */
        pd_unit_widths(dc, s->s, n, s->l + n);
        s->w = 0;
        for (int i = 0; i < n; i++) { s->l[i] = s->w; s->w += s->l[n + i]; s->l[n + i] = s->w; s->l[2 * n + i] = 0; }
    }
    if (dx) {                                                                                       /* the characters are as wide as the caller says, in visual order */
        memcpy(s->dx, dx, (size_t)n * 4);
        int *q = proc_alloc((size_t)n * 4);
        if (!q) { proc_free(s); return E_OUTOFMEMORY_; }
        for (int i = 0; i < n; i++) q[i] = i;
        for (int i = 1; i < n; i++) { const int t = q[i]; int j = i; for (; j > 0 && s->l[q[j - 1]] > s->l[t]; j--) q[j] = q[j - 1]; q[j] = t; }
        s->w = 0;
        for (int i = 0; i < n; i++) { s->l[q[i]] = s->w; s->w += dx[q[i]]; s->l[n + q[i]] = s->w; }
        proc_free(q);
    }
    ScriptBreak(s->s, n, NULL, s->la);
    s->size.cy = pd_widths(dc)[95];
    if ((flags & 4) && s->w > req) {                                                                /* SSA_CLIP: as many characters as fit */
        int w = 0, k = 0;
        for (; k < n && w + s->l[n + k] - s->l[k] <= req; k++) w += s->l[n + k] - s->l[k];
        s->out = k; s->clip = 1; s->clip_w = w;
    }
    s->size.cx = s->clip ? s->clip_w : s->w;
    s->magic = STR_MAGIC;
    *out = s;
    return 0;
}
static const SIZE *WINAPI ScriptString_pSize(void *p) { str *s = str_of(p); return s ? &s->size : NULL; }
static const int *WINAPI ScriptString_pcOutChars(void *p) { str *s = str_of(p); return s ? &s->out : NULL; }
static const SCRIPT_LOGATTR *WINAPI ScriptString_pLogAttr(void *p) { str *s = str_of(p); return s ? s->la : NULL; }
static HRESULT WINAPI ScriptStringValidate(void *p) { return str_of(p) ? 0 : E_INVALIDARG_; }
static HRESULT WINAPI ScriptStringGetLogicalWidths(void *p, int *dx)
{
    str *s = str_of(p);
    if (!s || !dx) return E_INVALIDARG_;
    for (int i = 0; i < s->n; i++) dx[i] = s->l[s->n + i] - s->l[i];
    return 0;
}
static HRESULT WINAPI ScriptStringGetOrder(void *p, UINT *order)                                       /* character -> its place from the left */
{
    str *s = str_of(p);
    if (!s || !order) return E_INVALIDARG_;
    u8 *lev = proc_alloc((size_t)s->n);
    if (!lev) return E_OUTOFMEMORY_;
    for (int i = 0; i < s->n; i++) lev[i] = (u8)s->l[2 * s->n + i];
    const HRESULT hr = ScriptLayout(s->n, lev, NULL, (int *)order);
    proc_free(lev);
    return hr;
}
static HRESULT WINAPI ScriptStringCPtoX(void *p, int cp, BOOL trail, int *x)
{
    str *s = str_of(p);
    if (!s || !x) return E_INVALIDARG_;
    if (cp < 0 || cp >= s->n) return E_INVALIDARG_;
    *x = s->l[((s->l[2 * s->n + cp] & 1) != (trail != 0) ? s->n : 0) + cp];
    return 0;
}
static HRESULT WINAPI ScriptStringXtoCP(void *p, int x, int *cp, int *trail)
{
    str *s = str_of(p);
    if (!s || !cp || !trail) return E_INVALIDARG_;
    if (x < 0 || x >= s->w) {
        const int before = (x < 0) != s->rtl;
        *cp = before ? -1 : s->n; *trail = before;
        return 0;
    }
    for (int i = 0; i < s->n; i++) {
        const int a = s->l[i], b = s->l[s->n + i];
        if (x < a || x >= b) continue;
        *cp = i; *trail = (2 * (x - a) >= b - a) != (s->l[2 * s->n + i] & 1);
        return 0;
    }
    *cp = s->n; *trail = 0;
    return 0;
}
static HRESULT WINAPI ScriptStringOut(void *p, int x, int y, UINT opts, const RECT *rc, int a, int b, BOOL disabled)
{
    str *s = str_of(p);
    if (!s) return E_INVALIDARG_;
    text_args t = { s->dc, x, y, (opts & ~0x10u) | (s->rtl ? 0x80 : 0), rc, s->s, s->n, s->dx };
    if (s->clip) t.n = s->out;
    if (!SYS(NtTextOut, &t)) return E_FAIL_;
    if (a >= b) return 0;
    const COLORREF tc = GetTextColor(s->dc);
    SetTextColor(s->dc, disabled ? 0x6D6D6D : 0xFFFFFF);
    const int n = s->n, mode = SetBkMode(s->dc, 1);
    for (int i = a < 0 ? 0 : a; i < b && i < t.n; ) {                                                 /* the selected parts: highlighted, the text drawn again inside */
        int l = s->l[i], r = s->l[n + i], j = i + 1;
        for (; j < b && j < t.n && (s->l[j] == r || s->l[n + j] == l); j++) { if (s->l[j] < l) l = s->l[j]; if (s->l[n + j] > r) r = s->l[n + j]; }
        RECT part = { x + l, y, x + r, y + s->size.cy };
        if (rc && (opts & 4)) { if (part.left < rc->left) part.left = rc->left; if (part.right > rc->right) part.right = rc->right; if (part.top < rc->top) part.top = rc->top; if (part.bottom > rc->bottom) part.bottom = rc->bottom; }
        if (part.right > part.left && part.bottom > part.top) {
            text_args q = t;
            q.opts = (t.opts & ~2u) | 4; q.rc = &part;                                              /* ETO_CLIPPED */
            FillRect(s->dc, &part, GetSysColorBrush(disabled ? 15 : 13));                             /* COLOR_BTNFACE, COLOR_HIGHLIGHT */
            SYS(NtTextOut, &q);
        }
        i = j;
    }
    SetBkMode(s->dc, mode);
    SetTextColor(s->dc, tc);
    return 0;
}

#define E(n) { #n, (void *)n }
static const export_t usp10_exports[] = {
    E(ScriptApplyDigitSubstitution), E(ScriptApplyLogicalWidth), E(ScriptBreak), E(ScriptCPtoX), E(ScriptCacheGetHeight), E(ScriptFreeCache), E(ScriptGetCMap),
    E(ScriptGetFontProperties), E(ScriptGetGlyphABCWidth), E(ScriptGetLogicalWidths), E(ScriptGetProperties), E(ScriptIsComplex), E(ScriptItemize), E(ScriptJustify),
    E(ScriptLayout), E(ScriptPlace), E(ScriptRecordDigitSubstitution), E(ScriptShape), E(ScriptStringAnalyse), E(ScriptStringCPtoX), E(ScriptStringFree),
    E(ScriptStringGetLogicalWidths), E(ScriptStringGetOrder), E(ScriptStringOut), E(ScriptStringValidate), E(ScriptStringXtoCP), E(ScriptString_pLogAttr),
    E(ScriptString_pSize), E(ScriptString_pcOutChars), E(ScriptTextOut), E(ScriptXtoCP), { NULL, NULL }
};
USER_DLL(usp10, "usp10.dll", usp10_exports);
/* Windows' gdi32.dll exports the same functions, and mingw-w64 programs linked with
 * -lgdi32 first import them from there. */
USER_DLL(gdi32_usp10, "gdi32.dll", usp10_exports);
