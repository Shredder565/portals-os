/*
 * style.c - computed styles: which rules apply to an element (style sheets,
 * the style attribute, old presentational attributes), in which order, and
 * what their values mean. All lengths come out in device pixels (the page's
 * zoom is already in them).
 */
#include "css.h"
#include "ua.h"

/* ---- lengths ---------------------------------------------------------------------- */
static float ex_px(const LExpr *e, float base, int d)
{
    if (!e || d > 24) return 0;
    if (!e->op) return e->v + e->pct * base / 100;
    float a = ex_px(e->a, base, d + 1), b = ex_px(e->b, base, d + 1);
    switch (e->op) { case '+': return a + b; case '-': return a - b; case '*': return a * b; case 'm': return fmin2(a, b); case 'M': return fmax2(a, b); }
    return 0;
}
float len_px(const Len *l, float base) { if (l->k == L_EXPR) { float r = ex_px(l->e, base, 0); return r > 1e7f ? 1e7f : r < -1e7f ? -1e7f : r == r ? r : 0; } return l->v + l->pct * base / 100; }
static int ex_pct(const LExpr *e, int d) { return e && d < 24 && (e->pct != 0 || ex_pct(e->a, d + 1) || ex_pct(e->b, d + 1)); }
int len_has_pct(const Len *l) { return l->k == L_EXPR ? ex_pct(l->e, 0) : l->k == L_LEN && l->pct != 0; }

typedef struct { Page *p; Style *s; const Style *up; Node *n; Arena *a; float rem; int fs_pass; } Cx;
typedef struct { int kind; float v, pct; LExpr *e; } Val;      /* kind 0 bad, 1 a number, 2 a length */
#define CURCOL 0x00FEFEFEu
static float unit_px(Cx *c, const Tok *t)
{
    Page *p = c->p;
    float z = (float)p->zoom, em = c->fs_pass ? c->up->font_px : c->s->font_px, v = t->v;
    switch (t->unit) {
    case UN_PX: return v * z; case UN_EM: return v * em; case UN_REM: return v * c->rem; case UN_EX: case UN_CH: return v * em * 0.5f;
    case UN_VW: return v * (float)p->vw / 100; case UN_VH: return v * (float)p->vh / 100; case UN_VMIN: return v * (float)imin(p->vw, p->vh) / 100; case UN_VMAX: return v * (float)imax(p->vw, p->vh) / 100;
    case UN_PT: return v * z * 4 / 3; case UN_PC: return v * z * 16; case UN_IN: return v * z * 96; case UN_CM: return v * z * 37.795f; case UN_MM: return v * z * 3.7795f; case UN_Q: return v * z * 0.9449f;
    case UN_LH: return v * em * 1.2f;
    }
    return 0;
}
static int is_len_unit(int u) { return (u >= UN_PX && u <= UN_Q) || u == UN_LH; }
static LExpr *ex_of(Cx *c, Val v) { if (v.e) return v.e; LExpr *e = aa(c->a, sizeof *e); e->v = v.v; e->pct = v.pct; return e; }
static Val ex_op(Cx *c, int op, Val a, Val b) { LExpr *e = aa(c->a, sizeof *e); e->op = (u8)op; e->a = ex_of(c, a); e->b = ex_of(c, b); Val r = { 2, 0, 0, e }; return r; }
static Val calc_sum(Cx *c, const Tok *t, int *i, int n, int d);
static int func_end(const Tok *t, int i, int n) { int d = 0; for (; i < n; i++) { if (t[i].t == TK_FUNC || t[i].t == TK_LP) d++; else if (t[i].t == TK_RP) { if (!d) return i; d--; } } return n; }
static Val calc_atom(Cx *c, const Tok *t, int *i, int n, int d)
{
    Val v = { 0, 0, 0, NULL };
    if (*i >= n || d > 20) return v;
    const Tok *k = &t[*i];
    if (k->t == TK_NUM) { v.kind = 1; v.v = k->v; (*i)++; }
    else if (k->t == TK_PCT) { v.kind = 2; v.pct = k->v; (*i)++; }
    else if (k->t == TK_DIM && is_len_unit(k->unit)) { v.kind = 2; v.v = unit_px(c, k); (*i)++; }
    else if (k->t == TK_DIM && k->unit) { v.kind = 1; v.v = k->v; (*i)++; }
    else if (k->t == TK_LP || (k->t == TK_FUNC && (k->kw == K_calc || k->kw == K_w_calc))) { int e = func_end(t, *i + 1, n); (*i)++; v = calc_sum(c, t, i, e, d + 1); if (*i != e) v.kind = 0; *i = e + 1; }
    else if (k->t == TK_FUNC && (k->kw == K_min || k->kw == K_max || k->kw == K_clamp)) {
        int e = func_end(t, *i + 1, n), kw = k->kw, na = 0;
        Val a[8];
        (*i)++;
        while (*i < e && na < 8) { a[na] = calc_sum(c, t, i, e, d + 1); if (!a[na].kind) { *i = e + 1; return v; } na++; if (*i < e && t[*i].t == TK_COMMA) (*i)++; else break; }
        *i = e + 1;
        if (!na || (kw == K_clamp && na != 3)) return v;
        if (kw == K_clamp) { Val m = a[1]; na = 3; int lin = !a[0].e && !a[1].e && !a[2].e && !a[0].pct && !a[1].pct && !a[2].pct; if (lin) { m.v = fmax2(a[0].v, fmin2(a[1].v, a[2].v)); return m; } return ex_op(c, 'M', a[0], ex_op(c, 'm', a[1], a[2])); }
        v = a[0];
        for (int j = 1; j < na; j++) { if (!v.e && !a[j].e && !v.pct && !a[j].pct) v.v = kw == K_min ? fmin2(v.v, a[j].v) : fmax2(v.v, a[j].v); else v = ex_op(c, kw == K_min ? 'm' : 'M', v, a[j]); }
    }
    return v;
}
static Val calc_mul(Cx *c, const Tok *t, int *i, int n, int d)
{
    Val a = calc_atom(c, t, i, n, d);
    while (a.kind && *i < n && t[*i].t == TK_DELIM && (t[*i].ch == '*' || t[*i].ch == '/')) {
        int op = t[(*i)++].ch;
        Val b = calc_atom(c, t, i, n, d);
        if (!b.kind) return b;
        if (op == '/') { if (b.kind != 1 || b.v == 0) { a.kind = 0; return a; } b.v = 1 / b.v; }
        if (a.kind == 1 && b.kind == 2) { Val x = a; a = b; b = x; }
        if (b.kind != 1) { a.kind = 0; return a; }
        if (a.e) { Val k = { 1, b.v, 0, NULL }; a = ex_op(c, '*', a, k); } else { a.v *= b.v; a.pct *= b.v; }
    }
    return a;
}
static Val calc_sum(Cx *c, const Tok *t, int *i, int n, int d)
{
    Val a = calc_mul(c, t, i, n, d);
    while (a.kind && *i < n && ((t[*i].t == TK_DELIM && (t[*i].ch == '+' || t[*i].ch == '-')))) {
        int op = t[(*i)++].ch;
        Val b = calc_mul(c, t, i, n, d);
        if (!b.kind) return b;
        if (a.kind != b.kind) { if (a.kind == 1 && a.v == 0) a.kind = 2; else if (b.kind == 1 && b.v == 0) b.kind = 2; else { a.kind = 0; return a; } }
        if (a.e || b.e) a = ex_op(c, op, a, b); else { a.v += op == '+' ? b.v : -b.v; a.pct += op == '+' ? b.pct : -b.pct; }
    }
    return a;
}
/* a length, percentage or number at t[*i]; *i moves on when it is one */
static Val value(Cx *c, const Tok *t, int *i, int n) { int k = *i; Val v = calc_atom(c, t, &k, n, 0); if (v.kind) *i = k; return v; }
static int len_at(Cx *c, const Tok *t, int *i, int n, Len *o)
{
    int k = *i;
    Val v = value(c, t, &k, n);
    if (!v.kind || (v.kind == 1 && v.v != 0 && !c->p->quirks)) return 0;
    if (v.kind == 1) v.v *= (float)c->p->zoom;
    memset(o, 0, sizeof *o);
    if (v.e) { o->k = L_EXPR; o->e = v.e; } else { o->k = L_LEN; o->v = v.v; o->pct = v.pct; }
    *i = k;
    return 1;
}
static int size_at(Cx *c, const Tok *t, int *i, int n, Len *o)          /* also auto, none, min-content ... */
{
    if (*i < n && t[*i].t == TK_IDENT) {
        int k = -1;
        switch (t[*i].kw) { case K_auto: k = L_AUTO; break; case K_none: k = L_NONE; break; case K_min_content: k = L_MIN; break; case K_max_content: k = L_MAX; break; case K_fit_content: case K_moz_fit_content: k = L_FIT; break; case K_stretch: case K_w_fill: k = L_LEN; }
        if (k < 0) return 0;
        memset(o, 0, sizeof *o); o->k = (u8)k; if (k == L_LEN) o->pct = 100;
        (*i)++;
        return 1;
    }
    if (*i < n && t[*i].t == TK_FUNC && t[*i].kw == K_fit_content) { *i = func_end(t, *i + 1, n) + 1; memset(o, 0, sizeof *o); o->k = L_FIT; return 1; }
    return len_at(c, t, i, n, o);
}
static int num_at(Cx *c, const Tok *t, int *i, int n, float *o) { int k = *i; Val v = value(c, t, &k, n); if (v.kind != 1 || v.e) return 0; *o = v.v; *i = k; return 1; }
static float px_abs(Cx *c, const Tok *t, int *i, int n, int *ok) { Len l; *ok = len_at(c, t, i, n, &l) && !len_has_pct(&l); return *ok ? len_px(&l, 0) : 0; }

/* ---- colours --------------------------------------------------------------------------- */
static float hue(float a, float b, float h) { h = h - floorf(h); return h < 1 / 6.f ? a + (b - a) * 6 * h : h < .5f ? b : h < 2 / 3.f ? a + (b - a) * (2 / 3.f - h) * 6 : a; }
static int by(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : v == v ? (int)(v + .5f) : 0; }
static u32 rgba(float r, float g, float b, float a) { return (u32)by(a * 255) << 24 | (u32)by(r) << 16 | (u32)by(g) << 8 | (u32)by(b); }
static float gam(float v) { return (v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1 / 2.4f) - 0.055f) * 255; }
static u32 oklab(float L, float a, float b, float al)
{
    float l = L + .3963377774f * a + .2158037573f * b, m = L - .1055613458f * a - .0638541728f * b, s = L - .0894841775f * a - 1.291485548f * b;
    l = l * l * l; m = m * m * m; s = s * s * s;
    return rgba(gam(4.0767416621f * l - 3.3077115913f * m + .2309699292f * s), gam(-1.2684380046f * l + 2.6097574011f * m - .3413193965f * s), gam(-.0041960863f * l - .7034186147f * m + 1.707614701f * s), al);
}
static int color_at(Cx *c, const Tok *t, int *i, int n, u32 *out, int depth)
{
    if (*i >= n || depth > 6) return 0;
    const Tok *k = &t[*i];
    if (k->iscol) { *out = k->col; (*i)++; return 1; }
    if (k->t == TK_IDENT) { if (k->kw == K_transparent) *out = 0; else if (k->kw == K_currentcolor) *out = CURCOL; else return 0; (*i)++; return 1; }
    if (k->t != TK_FUNC) return 0;
    int e = func_end(t, *i + 1, n), j = *i + 1;
    if (k->kw == K_light_dark) { int q = j, r = color_at(c, t, &q, e, out, depth + 1); if (r) *i = e + 1; return r; }
    if (k->kw == K_color_mix) {                            /* mixed in sRGB whatever the space says */
        u32 col[2] = { 0, 0 };
        float pc[2] = { -1, -1 };
        while (j < e && t[j].t != TK_COMMA) j++;
        for (int q = 0; q < 2; q++) { j++; if (j < e && t[j].t == TK_PCT) pc[q] = t[j++].v; if (!color_at(c, t, &j, e, &col[q], depth + 1)) return 0; if (j < e && t[j].t == TK_PCT) pc[q] = t[j++].v; }
        for (int q = 0; q < 2; q++) if (col[q] == CURCOL) col[q] = c->s->color;
        float a = pc[0] >= 0 ? pc[0] / 100 : pc[1] >= 0 ? 1 - pc[1] / 100 : .5f, b = 1 - a, aa_ = (float)(col[0] >> 24) / 255, ab = (float)(col[1] >> 24) / 255, al = aa_ * a + ab * b;
        if (al <= 0) { *out = 0; *i = e + 1; return 1; }
#define MX(sh) (((float)(col[0] >> sh & 255) * aa_ * a + (float)(col[1] >> sh & 255) * ab * b) / al)
        *out = rgba(MX(16), MX(8), MX(0), al);
#undef MX
        *i = e + 1;
        return 1;
    }
    float v[4] = { 0, 0, 0, 1 };
    u8 pct[4] = { 0, 0, 0, 0 };
    int m = 0;
    if (j < e && t[j].t == TK_IDENT && t[j].kw == K_from) return 0;
    for (; j < e && m < 4; ) {
        if (t[j].t == TK_COMMA || (t[j].t == TK_DELIM && t[j].ch == '/')) { j++; continue; }
        if (t[j].t == TK_IDENT && t[j].kw == K_none) { v[m++] = 0; j++; continue; }
        if (t[j].t == TK_PCT) { v[m] = t[j].v; pct[m++] = 1; j++; continue; }
        if (t[j].t == TK_DIM) { v[m++] = t[j].v * (t[j].unit == UN_TURN ? 360 : t[j].unit == UN_RAD ? 57.29578f : t[j].unit == UN_GRAD ? .9f : 1); j++; continue; }
        if (!num_at(c, t, &j, e, &v[m])) return 0;
        m++;
    }
    if (m < 3) return 0;
    float al = pct[3] ? v[3] / 100 : v[3];
    switch (k->kw) {
    case K_rgb: case K_rgba: for (int q = 0; q < 3; q++) if (pct[q]) v[q] *= 2.55f; *out = rgba(v[0], v[1], v[2], al); break;
    case K_hsl: case K_hsla: { float h = v[0] / 360, s = v[1] / 100, l = v[2] / 100, b = l <= .5f ? l * (1 + s) : l + s - l * s, a = 2 * l - b; *out = rgba(hue(a, b, h + 1 / 3.f) * 255, hue(a, b, h) * 255, hue(a, b, h - 1 / 3.f) * 255, al); break; }
    case K_hwb: { float w = v[1] / 100, b = v[2] / 100; if (w + b > 1) { float q = w + b; w /= q; b /= q; } for (int q = 0; q < 3; q++) v[q] = hue(0, 1, v[0] / 360 + (1 - (float)q) / 3) ; *out = rgba((v[0] * (1 - w - b) + w) * 255, (v[1] * (1 - w - b) + w) * 255, (v[2] * (1 - w - b) + w) * 255, al); break; }
    case K_oklab: *out = oklab(pct[0] ? v[0] / 100 : v[0], pct[1] ? v[1] * .004f : v[1], pct[2] ? v[2] * .004f : v[2], al); break;
    case K_oklch: { float C = pct[1] ? v[1] * .004f : v[1]; *out = oklab(pct[0] ? v[0] / 100 : v[0], C * cosf(v[2] / 57.29578f), C * sinf(v[2] / 57.29578f), al); break; }
    case K_lab: case K_lch: { float a = v[1], b = v[2]; if (k->kw == K_lch) { a = v[1] * cosf(v[2] / 57.29578f); b = v[1] * sinf(v[2] / 57.29578f); } *out = oklab(v[0] / 100, a / 300, b / 300, al); break; }    /* close enough */
    default: return 0;
    }
    if (*out == CURCOL) *out = 0;
    *i = e + 1;
    return 1;
}

/* ---- var() ----------------------------------------------------------------------------------- */
typedef struct { Tok *t; int n, cap, bad; } TV;
static void tv_add(Cx *c, TV *o, const Tok *t, int n)
{
    if (n <= 0) return;
    if (o->n + n > 8000) { o->bad = 1; return; }
    if (o->n + n + 1 > o->cap) { int cap = (o->n + n) * 2 + 16; Tok *x = aa(c->a, (size_t)cap * sizeof *x); if (o->n) memcpy(x, o->t, (size_t)o->n * sizeof *x); o->t = x; o->cap = cap; }
    memcpy(o->t + o->n, t, (size_t)n * sizeof *t);
    o->n += n;
}
static int subst(Cx *c, Vars *vs, const Tok *t, int n, TV *o, int depth);
static int var_find(Cx *c, Vars *vs, int name, const Tok **t, int *n, int depth)
{
    for (; vs; vs = vs->up) for (int i = 0; i < vs->n; i++) if (vs->v[i].name == name) {
        if (!vs->v[i].done) {
            if (vs->v[i].busy) return 0;
            vs->v[i].busy = 1;
            TV o = { 0, 0, 0, 0 };
            int ok = subst(c, vs, vs->v[i].t, vs->v[i].nt, &o, depth + 1);
            vs->v[i].busy = 0; vs->v[i].done = 1;
            vs->v[i].t = o.t; vs->v[i].nt = ok ? o.n : -1;
        }
        *t = vs->v[i].t; *n = vs->v[i].nt;
        return *n >= 0 && !(*n == 1 && ((*t)[0].kw == K_initial));
    }
    return 0;
}
static int subst(Cx *c, Vars *vs, const Tok *t, int n, TV *o, int depth)
{
    if (depth > 24) return 0;
    for (int i = 0; i < n; i++) {
        if (t[i].t == TK_FUNC && (t[i].kw == K_var || t[i].kw == K_env)) {
            int e = func_end(t, i + 1, n), cm = i + 2;
            const Tok *v;
            int vn;
            if (i + 1 < e && t[i + 1].t == TK_IDENT && t[i].kw == K_var && var_find(c, vs, name_find(&c->p->names, t[i + 1].s, t[i + 1].n), &v, &vn, depth)) { int at = o->n; tv_add(c, o, v, vn); if (o->n > at) o->t[at].ws |= t[i].ws; }
            else if (cm < e && t[cm].t == TK_COMMA) { if (!subst(c, vs, t + cm + 1, e - cm - 1, o, depth + 1)) return 0; }
            else if (t[i].kw == K_env) { Tok z; memset(&z, 0, sizeof z); z.t = TK_DIM; z.unit = UN_PX; z.ws = 1; tv_add(c, o, &z, 1); }
            else return 0;
            i = e;
        } else tv_add(c, o, &t[i], 1);
        if (o->bad) return 0;
    }
    return 1;
}

/* ---- applying declarations ------------------------------------------------------------------------ */
static const struct { u16 off, len; u8 inh; } fields[] = { { 0, 0, 0 },
#define P(i, nm, in, a, b) { offsetof(Style, a), (u16)(offsetof(Style, b) + sizeof(((Style *)0)->b) - offsetof(Style, a)), in },
#include "props.h"
#undef P
};
static void init_style(Page *p, Style *s)
{
    memset(s, 0, sizeof *s);
    s->color = 0xFF000000u; s->font_px = zpx(p, 16); s->weight = 400; s->family = WEB_SERIF; s->visible = 1; s->list = LS_DISC;
    s->display = D_INLINE; s->shrink = 1; s->opacity = 1; s->bc[0] = s->bc[1] = s->bc[2] = s->bc[3] = CURCOL; s->olc = CURCOL; s->shc = CURCOL; s->decor_c = CURCOL;
    for (int i = 0; i < 4; i++) { s->mar[i].k = L_LEN; s->pad[i].k = L_LEN; s->radius[i].k = L_LEN; }
    s->minw.k = s->minh.k = L_AUTO; s->maxw.k = s->maxh.k = L_NONE; s->basis.k = L_AUTO; s->tx.k = s->ty.k = L_LEN; s->gap_r.k = s->gap_c.k = L_LEN;
    s->bgx.k = s->bgy.k = L_LEN; s->bgw.k = s->bgh.k = L_AUTO; s->objx.k = s->objy.k = L_LEN; s->objx.pct = s->objy.pct = 50; s->aself = s->jself = JC_AUTO;
}
static const Style *initial(Page *p) { static Style s; static double z; if (z != p->zoom) { init_style(p, &s); z = p->zoom; } return &s; }
#define FS_MED 16
static float font_size(Cx *c, const Tok *t, int *i, int n, int *ok)
{
    float up = c->up->font_px, z = (float)c->p->zoom;
    *ok = 1;
    if (t[*i].t == TK_IDENT) {
        static const float sz[] = { 9, 10, 13, 16, 18, 24, 32, 48 };
        int kw = t[(*i)++].kw;
        switch (kw) {
        case K_xx_small: return sz[0] * z; case K_x_small: return sz[1] * z; case K_small: return sz[2] * z; case K_medium: return FS_MED * z; case K_large: return sz[4] * z; case K_x_large: return sz[5] * z; case K_xx_large: return sz[6] * z; case K_xxx_large: return sz[7] * z;
        case K_smaller: return up / 1.2f; case K_larger: return up * 1.2f;
        }
        (*i)--; *ok = 0;
        return up;
    }
    Len l;
    c->fs_pass = 1;
    *ok = len_at(c, t, i, n, &l);
    c->fs_pass = 0;
    float v = *ok ? len_px(&l, up) : up;
    if (v < 0) *ok = 0;
    return v;
}
static int family(const Tok *t, int i, int n)
{
    static const struct { const char *s; u8 f; } known[] = { { "mono", WEB_MONO }, { "courier", WEB_MONO }, { "consolas", WEB_MONO }, { "menlo", WEB_MONO }, { "monaco", WEB_MONO }, { "terminal", WEB_MONO }, { "code", WEB_MONO },
        { "arial", WEB_SANS }, { "helvetica", WEB_SANS }, { "verdana", WEB_SANS }, { "tahoma", WEB_SANS }, { "segoe", WEB_SANS }, { "roboto", WEB_SANS }, { "sans", WEB_SANS }, { "system", WEB_SANS }, { "trebuchet", WEB_SANS }, { "calibri", WEB_SANS }, { "ubuntu", WEB_SANS },
        { "times", WEB_SERIF }, { "georgia", WEB_SERIF }, { "garamond", WEB_SERIF }, { "palatino", WEB_SERIF }, { "cambria", WEB_SERIF }, { "charter", WEB_SERIF }, { "serif", WEB_SERIF } };
    for (; i < n; i++) if (t[i].t == TK_IDENT || t[i].t == TK_STR) for (int k = 0; k < COUNT(known); k++) if (istrstr(t[i].s, known[k].s)) return known[k].f;
    return -1;
}
static void line_height(Cx *c, const Tok *t, int *i, int n)
{
    Style *s = c->s;
    if (t[*i].t == TK_IDENT) { if (t[(*i)++].kw == K_normal) { s->line_k = 0; s->line_h = 0; } return; }
    float f;
    if (num_at(c, t, i, n, &f)) { if (f >= 0) { s->line_k = 1; s->line_h = f; } return; }
    Len l;
    if (len_at(c, t, i, n, &l)) { float v = len_px(&l, s->font_px); if (v >= 0) { s->line_k = 2; s->line_h = v; } }
}
static int bstyle(int kw) { switch (kw) { case K_none: return BS_NONE; case K_hidden: return BS_HIDDEN; case K_solid: return BS_SOLID; case K_dashed: return BS_DASHED; case K_dotted: return BS_DOTTED; case K_double_: return BS_DOUBLE; case K_groove: return BS_GROOVE; case K_ridge: return BS_RIDGE; case K_inset: return BS_INSET; case K_outset: return BS_OUTSET; } return -1; }
static int bwidth(Cx *c, const Tok *t, int *i, int n, float *w)
{
    float z = (float)c->p->zoom;
    int ok;
    if (t[*i].t == TK_IDENT) { switch (t[*i].kw) { case K_thin: *w = z; break; case K_medium: *w = 3 * z; break; case K_thick: *w = 5 * z; break; default: return 0; } (*i)++; return 1; }
    int k = *i;
    float v = px_abs(c, t, &k, n, &ok);
    if (!ok || v < 0) return 0;
    *w = v > 0 && v < 1 ? 1 : floorf(v);
    *i = k;
    return 1;
}
static void border_side(Cx *c, const Tok *t, int n, int side, int all)
{
    float w = 3 * (float)c->p->zoom;
    int st = BS_NONE;
    u32 col = CURCOL;
    for (int i = 0; i < n; ) {
        if (t[i].t == TK_IDENT && bstyle(t[i].kw) >= 0) { st = bstyle(t[i++].kw); continue; }
        if (bwidth(c, t, &i, n, &w) || color_at(c, t, &i, n, &col, 0)) continue;
        return;
    }
    for (int k = 0; k < 4; k++) if (all || k == side) { c->s->bw[k] = w; c->s->bs[k] = (u8)st; c->s->bc[k] = col; }
}
/* 1 to 4 values for the four sides */
static int four(int cnt, int side) { static const u8 m[5][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 1, 0, 1 }, { 0, 1, 2, 1 }, { 0, 1, 2, 3 } }; return m[cnt][side]; }
static void sides(Cx *c, const Tok *t, int n, Len *o, int autos)
{
    Len l[4];
    int k = 0, i = 0;
    while (i < n && k < 4) { if (autos ? !size_at(c, t, &i, n, &l[k]) : !len_at(c, t, &i, n, &l[k])) return; k++; }
    if (k && i == n) for (int s = 0; s < 4; s++) o[s] = l[four(k, s)];
}
static void pair(Cx *c, const Tok *t, int n, Len *a, Len *b) { Len x, y; int i = 0; if (!size_at(c, t, &i, n, &x)) return; y = x; if (i < n && !size_at(c, t, &i, n, &y)) return; *a = x; *b = y; }
static int align_kw(const Tok *t, int *i, int n)
{
    while (*i < n && t[*i].t == TK_IDENT && (t[*i].kw == K_safe || t[*i].kw == K_unsafe || t[*i].kw == K_first || t[*i].kw == K_last)) (*i)++;
    if (*i >= n) return -1;
    switch (t[(*i)++].kw) {
    case K_normal: return JC_NORMAL; case K_auto: return JC_AUTO; case K_start: case K_flex_start: case K_self_start: case K_left: return JC_START; case K_end: case K_flex_end: case K_self_end: case K_right: return JC_END;
    case K_center: return JC_CENTER; case K_space_between: return JC_BETWEEN; case K_space_around: return JC_AROUND; case K_space_evenly: return JC_EVENLY; case K_stretch: return JC_STRETCH; case K_baseline: return JC_BASELINE;
    }
    return -1;
}
static int bg_pos1(Cx *c, const Tok *t, int *i, int n, Len *o, int *axis)
{
    *axis = 0;
    memset(o, 0, sizeof *o); o->k = L_LEN;
    if (*i < n && t[*i].t == TK_IDENT) {
        switch (t[*i].kw) { case K_left: *axis = 1; break; case K_right: *axis = 1; o->pct = 100; break; case K_top: *axis = 2; break; case K_bottom: *axis = 2; o->pct = 100; break; case K_center: o->pct = 50; break; default: return 0; }
        (*i)++;
        return 1;
    }
    return len_at(c, t, i, n, o);
}
static int bg_pos(Cx *c, const Tok *t, int *i, int n, Len *x, Len *y)
{
    Len a, b;
    int ax, bx = 0, k = *i;
    if (!bg_pos1(c, t, &k, n, &a, &ax)) return 0;
    memset(&b, 0, sizeof b); b.k = L_LEN; b.pct = 50;
    Len off;
    int j = k;
    if (ax && a.pct == 100 && j < n && len_at(c, t, &j, n, &off) && j < n && t[j].t == TK_IDENT) { a.v = -off.v; a.pct = 100 - off.pct; k = j; }      /* "right 10px bottom 5px" */
    else if (ax && a.pct == 0 && j < n && t[j].t != TK_IDENT && len_at(c, t, &j, n, &off) && j < n && t[j].t == TK_IDENT) { a = off; k = j; }
    if (bg_pos1(c, t, &k, n, &b, &bx)) { j = k; if (bx && j < n && len_at(c, t, &j, n, &off)) { if (b.pct == 100) { b.v = -off.v; b.pct = 100 - off.pct; } else b = off; k = j; } }
    if (ax == 2 || bx == 1) { Len q = a; a = b; b = q; }
    *x = a; *y = b; *i = k;
    return 1;
}
static int gradient(Cx *c, const Tok *t, int *i, int n, Grad **out)
{
    int kw = t[*i].kw, e = func_end(t, *i + 1, n), j = *i + 1, cnt = 0, d = 0;
    for (int k = j; k < e; k++) { if (t[k].t == TK_FUNC) d++; else if (t[k].t == TK_RP) d--; else if (t[k].t == TK_COMMA && !d) cnt++; }
    if (cnt > 60) return 0;
    Grad *g = aa(c->a, sizeof *g + (size_t)(cnt + 1) * 2 * sizeof g->s[0]);
    g->radial = kw == K_radial_gradient || kw == K_repeating_radial_gradient || kw == K_conic_gradient;
    g->repeat = kw == K_repeating_linear_gradient || kw == K_repeating_radial_gradient;
    g->angle = 180; g->has_angle = 1;
    int s = j;
    u32 col;
    if (s < e && !color_at(c, t, &s, e, &col, 0)) {        /* the first argument is a direction or shape */
        s = j;
        if (t[s].t == TK_DIM || t[s].t == TK_NUM) { g->angle = t[s].v * (t[s].unit == UN_TURN ? 360 : t[s].unit == UN_RAD ? 57.29578f : t[s].unit == UN_GRAD ? .9f : 1); if (kw == K_w_linear_gradient) g->angle = 90 - g->angle; }
        else if (t[s].kw == K_to || kw == K_w_linear_gradient) { int m = 0; for (int k = s; k < e && t[k].t != TK_COMMA; k++) m |= t[k].kw == K_top ? 1 : t[k].kw == K_right ? 2 : t[k].kw == K_bottom ? 4 : t[k].kw == K_left ? 8 : 0; if (kw == K_w_linear_gradient) m = (m & 3) << 2 | m >> 2; g->to = m; g->has_angle = 0; }
        while (s < e && t[s].t != TK_COMMA) { if (t[s].kw == K_circle) g->circle = 1; if (t[s].t == TK_FUNC) s = func_end(t, s + 1, e); s++; }
        j = s + 1;
    }
    while (j < e) {
        Len l;
        if (!color_at(c, t, &j, e, &col, 0)) { if (len_at(c, t, &j, e, &l)) { j++; continue; } return 0; }
        if (col == CURCOL) col = c->s->color;
        int first = 1;
        do {
            g->s[g->n].c = col; g->s[g->n].kind = 0;
            if (j < e && t[j].t != TK_COMMA) { if (t[j].t == TK_DIM && t[j].unit >= UN_DEG && t[j].unit <= UN_TURN) { g->s[g->n].kind = 1; g->s[g->n].at = t[j++].v / 360; } else if (!len_at(c, t, &j, e, &l)) return 0; else if (len_has_pct(&l)) { g->s[g->n].kind = 1; g->s[g->n].at = len_px(&l, 1); } else { g->s[g->n].kind = 2; g->s[g->n].at = len_px(&l, 0); } }
            else if (!first) break;
            g->n++; first = 0;
        } while (j < e && t[j].t != TK_COMMA && g->n < (cnt + 1) * 2);
        if (j < e) j++;
    }
    if (g->n < 1) return 0;
    *out = g;
    *i = e + 1;
    return 1;
}
/* an image of a background or of content at t[*i] */
static int image_at(Cx *c, const Tok *t, int *i, int n, Image **im, Grad **g)
{
    if (*i >= n) return 0;
    if (t[*i].t == TK_URL) { *im = image_get(c->p, t[*i].s); *g = NULL; (*i)++; return 1; }
    if (t[*i].t == TK_IDENT && t[*i].kw == K_none) { *im = NULL; *g = NULL; (*i)++; return 1; }
    if (t[*i].t != TK_FUNC) return 0;
    switch (t[*i].kw) {
    case K_linear_gradient: case K_radial_gradient: case K_repeating_linear_gradient: case K_repeating_radial_gradient: case K_conic_gradient: case K_w_linear_gradient: *im = NULL; return gradient(c, t, i, n, g);
    case K_image_set: case K_w_image_set: { int e = func_end(t, *i + 1, n); for (int k = *i + 1; k < e; k++) if (t[k].t == TK_URL) { *im = image_get(c->p, t[k].s); *g = NULL; *i = e + 1; return 1; } *i = e + 1; return 0; }
    }
    return 0;
}
static int bgrep(int kw) { switch (kw) { case K_repeat: return 0; case K_repeat_x: return 1; case K_repeat_y: return 2; case K_no_repeat: return 3; case K_space: case K_round: return 0; } return -1; }
static void bg_size(Cx *c, const Tok *t, int *i, int n)
{
    Style *s = c->s;
    if (*i < n && t[*i].t == TK_IDENT && (t[*i].kw == K_cover || t[*i].kw == K_contain)) { s->bgsize_k = t[(*i)++].kw == K_cover ? 1 : 2; return; }
    Len a, b;
    if (!size_at(c, t, i, n, &a)) return;
    memset(&b, 0, sizeof b);
    if (*i < n) { int k = *i; if (size_at(c, t, &k, n, &b)) *i = k; }
    s->bgsize_k = 0; s->bgw = a; s->bgh = b;
}
static int layer_end(const Tok *t, int i, int n) { int d = 0; for (; i < n; i++) { if (t[i].t == TK_FUNC || t[i].t == TK_LP) d++; else if (t[i].t == TK_RP) d--; else if (t[i].t == TK_COMMA && !d) return i; } return n; }
static void background(Cx *c, const Tok *t, int n)
{
    Style *s = c->s;
    const Style *in = initial(c->p);
    s->bg = 0; s->bgimg = NULL; s->grad = NULL; s->bgrep = 0; s->bgsize_k = 0; s->bgx = in->bgx; s->bgy = in->bgy; s->bgw = in->bgw; s->bgh = in->bgh; s->bgclip = 0;
    for (int i = 0; i < n; ) {                             /* one picture is kept: the first layer that has one */
        int e = layer_end(t, i, n), use = !s->bgimg && !s->grad;
        Style keep = *s;
        while (i < e) {
            u32 col;
            Len x, y;
            if (image_at(c, t, &i, e, &s->bgimg, &s->grad)) continue;
            if (color_at(c, t, &i, e, &col, 0)) { s->bg = col; continue; }
            if (t[i].t == TK_IDENT && bgrep(t[i].kw) >= 0) { s->bgrep = (u8)bgrep(t[i++].kw); continue; }
            if (bg_pos(c, t, &i, e, &x, &y)) { s->bgx = x; s->bgy = y; if (i < e && t[i].t == TK_DELIM && t[i].ch == '/') { i++; bg_size(c, t, &i, e); } continue; }
            if (t[i].t == TK_IDENT && t[i].kw == K_text) s->bgclip = 1;
            i++;
        }
        if (!use) { u32 b = s->bg; *s = keep; if (b) s->bg = b; }
        i = e + 1;
    }
}
static int track1(Cx *c, const Tok *t, int *i, int n, Track *o)
{
    memset(o, 0, sizeof *o);
    if (*i >= n) return 0;
    const Tok *k = &t[*i];
    if (k->t == TK_DIM && k->unit == UN_FR) { o->k = 1; o->v = k->v; o->mk = 2; (*i)++; return 1; }
    if (k->t == TK_IDENT) { o->k = o->mk = k->kw == K_auto ? 2 : k->kw == K_min_content ? 3 : k->kw == K_max_content ? 4 : 9; if (o->k == 9) return 0; (*i)++; return 1; }
    if (k->t == TK_FUNC && k->kw == K_minmax) {
        int e = func_end(t, *i + 1, n), j = *i + 1;
        Track a, b;
        if (!track1(c, t, &j, e, &a) || j >= e || t[j].t != TK_COMMA) return 0;
        j++;
        if (!track1(c, t, &j, e, &b)) return 0;
        *o = b; o->mk = a.k == 1 ? 2 : a.k; o->min = a.len;
        *i = e + 1;
        return 1;
    }
    if (k->t == TK_FUNC && k->kw == K_fit_content) { int e = func_end(t, *i + 1, n), j = *i + 1; if (!len_at(c, t, &j, e, &o->len)) return 0; o->k = 2; o->mk = 2; o->fit = 1; *i = e + 1; return 1; }
    if (!len_at(c, t, i, n, &o->len)) return 0;
    o->min = o->len;
    return 1;
}
static Tracks *tracks(Cx *c, const Tok *t, int n)
{
    if (n == 1 && t[0].t == TK_IDENT && (t[0].kw == K_none || t[0].kw == K_subgrid)) return NULL;
    Track tmp[200];
    int k = 0, at = -1, an = 0, fit = 0;
    for (int i = 0; i < n && k < 190; ) {
        if (t[i].t == TK_LB) { while (i < n && t[i].t != TK_RB) i++; i++; continue; }        /* line names: not used */
        if (t[i].t == TK_FUNC && t[i].kw == K_repeat) {
            int e = func_end(t, i + 1, n), j = i + 1, cnt = 0, b = k;
            if (j >= e) return NULL;
            if (t[j].t == TK_NUM) cnt = (int)t[j].v;
            else if (t[j].kw == K_auto_fill || t[j].kw == K_auto_fit) { at = k; fit = t[j].kw == K_auto_fit; cnt = 1; } else return NULL;
            j += 2;
            while (j < e && k < 190) { if (t[j].t == TK_LB) { while (j < e && t[j].t != TK_RB) j++; j++; continue; } if (!track1(c, t, &j, e, &tmp[k])) return NULL; k++; }
            int g = k - b;
            if (at == b) an = g;
            for (int r = 1; r < cnt && g; r++) for (int q = 0; q < g && k < 190; q++) { tmp[k] = tmp[b + q]; k++; }
            i = e + 1;
            continue;
        }
        if (!track1(c, t, &i, n, &tmp[k])) return NULL;
        k++;
    }
    if (!k) return NULL;
    Tracks *o = aa(c->a, sizeof *o + (size_t)k * sizeof(Track));
    o->n = k; o->auto_rep_at = at; o->auto_rep_n = an; o->auto_fit = fit;
    memcpy(o->t, tmp, (size_t)k * sizeof(Track));
    return o;
}
static Areas *areas(Cx *c, const Tok *t, int n)
{
    Areas *o = aa(c->a, sizeof *o + 64 * sizeof o->a[0]);
    int row = 0;
    for (int i = 0; i < n; i++) {
        if (t[i].t != TK_STR) continue;
        int col = 0;
        for (const char *s = t[i].s; *s; ) {
            while (is_ws((u8)*s)) s++;
            const char *e = s;
            while (*e && !is_ws((u8)*e)) e++;
            if (e == s) break;
            if (*s != '.') {
                int nm = name_of(&c->p->names, s, (int)(e - s)), k = 0;
                while (k < o->n && o->a[k].name != nm) k++;
                if (k == o->n && k < 64) { o->a[k].name = nm; o->a[k].r0 = (short)row; o->a[k].c0 = (short)col; o->a[k].r1 = (short)row; o->a[k].c1 = (short)col; o->n++; }
                if (k < o->n) { if (row + 1 > o->a[k].r1) o->a[k].r1 = (short)(row + 1); if (col + 1 > o->a[k].c1) o->a[k].c1 = (short)(col + 1); }
            }
            s = e;
            if (++col > 200) break;
        }
        if (++row > 200) break;
    }
    return o->n ? o : NULL;
}
/* grid lines: positive or negative numbers; "span n" is kept as 1000 + n; 0 auto; a name -> garea */
static short grid_line(Cx *c, const Tok *t, int n)
{
    int span = 0, v = 0;
    for (int i = 0; i < n; i++) {
        if (t[i].kw == K_span) span = 1;
        else if (t[i].t == TK_NUM) v = (int)t[i].v;
        else if (t[i].t == TK_IDENT && t[i].kw != K_auto) c->s->garea = name_of(&c->p->names, t[i].s, t[i].n);
    }
    if (v > 500) v = 500;
    if (v < -500) v = -500;
    return (short)(span ? 1000 + imax(1, v) : v);
}
static void grid_pair(Cx *c, const Tok *t, int n, short *a, short *b)
{
    int s = 0;
    while (s < n && !(t[s].t == TK_DELIM && t[s].ch == '/')) s++;
    *a = grid_line(c, t, s);
    *b = s < n ? grid_line(c, t + s + 1, n - s - 1) : 0;
}
static Content *content(Cx *c, const Tok *t, int n)
{
    if (n == 1 && (t[0].kw == K_none || t[0].kw == K_normal)) return NULL;
    Content *o = aa(c->a, sizeof *o + (size_t)n * sizeof o->i[0]);
    for (int i = 0; i < n; i++) {
        int k = -1, arg = 0;
        const char *s = NULL;
        if (t[i].t == TK_STR) { k = 0; s = t[i].s; }
        else if (t[i].t == TK_URL) { k = 3; s = t[i].s; }
        else if (t[i].t == TK_IDENT && (t[i].kw == K_open_quote || t[i].kw == K_close_quote)) k = t[i].kw == K_open_quote ? 4 : 5;
        else if (t[i].t == TK_FUNC) {
            int e = func_end(t, i + 1, n);
            if (t[i].kw == K_attr && i + 1 < e && t[i + 1].s) { k = 1; arg = name_of(&c->p->names, t[i + 1].s, t[i + 1].n); }
            else if ((t[i].kw == K_counter || t[i].kw == K_counters) && i + 1 < e && t[i + 1].s) { k = 2; arg = name_of(&c->p->names, t[i + 1].s, t[i + 1].n); s = t[i].kw == K_counters && i + 3 < e && t[i + 3].t == TK_STR ? t[i + 3].s : NULL; }
            i = e;
        } else if (t[i].t == TK_DELIM && t[i].ch == '/') break;         /* alternative text follows */
        if (k >= 0) { o->i[o->n].k = (u8)k; o->i[o->n].s = s; o->i[o->n++].arg = arg; }
    }
    return o;
}
static int list_type(const Tok *t)
{
    switch (t->kw) {
    case K_none: return LS_NONE; case K_disc: return LS_DISC; case K_circle: return LS_CIRCLE; case K_square: return LS_SQUARE; case K_decimal: return LS_DECIMAL; case K_decimal_leading_zero: return LS_DECZERO;
    case K_lower_alpha: case K_lower_latin: return LS_LALPHA; case K_upper_alpha: case K_upper_latin: return LS_UALPHA; case K_lower_roman: return LS_LROMAN; case K_upper_roman: return LS_UROMAN; case K_lower_greek: return LS_LGREEK;
    }
    if (t->t == TK_IDENT && ieq(t->s, "disclosure-closed")) return 20;
    if (t->t == TK_IDENT && ieq(t->s, "disclosure-open")) return 21;
    return -1;
}
static int overflow_kw(int kw) { return kw == K_visible ? OV_VISIBLE : kw == K_hidden ? OV_HIDDEN : kw == K_scroll ? OV_SCROLL : kw == K_auto ? OV_AUTO : kw == K_clip ? OV_CLIP : -1; }
static void transform(Cx *c, const Tok *t, int n)
{
    Style *s = c->s;
    memset(&s->tx, 0, sizeof s->tx); memset(&s->ty, 0, sizeof s->ty); s->tx.k = s->ty.k = L_LEN;
    for (int i = 0; i < n; i++) if (t[i].t == TK_FUNC) {   /* only moving is done; turning and scaling are not */
        int e = func_end(t, i + 1, n), j = i + 1;
        Len a, b;
        memset(&b, 0, sizeof b); b.k = L_LEN;
        if (t[i].kw == K_translate || t[i].kw == K_translate3d) { if (len_at(c, t, &j, e, &a)) { j++; if (j < e) len_at(c, t, &j, e, &b); s->tx = a; s->ty = b; } }
        else if (t[i].kw == K_translatex) { if (len_at(c, t, &j, e, &a)) s->tx = a; }
        else if (t[i].kw == K_translatey) { if (len_at(c, t, &j, e, &a)) s->ty = a; }
        i = e;
    }
}
static int cur_kw(int kw)
{
    switch (kw) { case K_pointer: return 1 + WEB_CUR_HAND; case K_text: return 1 + WEB_CUR_TEXT; case K_wait: case K_progress: return 1 + WEB_CUR_WAIT; case K_move: case K_grab: case K_grabbing: return 1 + WEB_CUR_MOVE; case K_not_allowed: return 1 + WEB_CUR_NO; case K_crosshair: return 1 + WEB_CUR_CROSS; case K_default: case K_help: return 1 + WEB_CUR_ARROW; }
    return 0;
}
static void decor(Cx *c, const Tok *t, int n, int shorthand)
{
    int d = 0, ok = 0;
    u32 col = CURCOL;
    for (int i = 0; i < n; ) {
        if (t[i].kw == K_none) { ok = 1; i++; } else if (t[i].kw == K_underline) { d |= 1; ok = 1; i++; } else if (t[i].kw == K_overline) { d |= 2; ok = 1; i++; } else if (t[i].kw == K_line_through) { d |= 4; ok = 1; i++; }
        else if (!color_at(c, t, &i, n, &col, 0)) i++;
    }
    if (ok || shorthand) { c->s->decor = (u8)d; if (shorthand) c->s->decor_c = col; }
}
static int border_idx(int p, int base) { return (p - base); }

static void apply(Cx *c, const Decl *d)
{
    Style *s = c->s;
    const Tok *t = d->tok;
    int n = d->ntok, pr = d->prop, i = 0, ok, k;
    if (pr == P_CUSTOM) return;
    TV o = { 0, 0, 0, 0 };
    if (d->has_var) { if (!subst(c, s->vars, t, n, &o, 0) || !o.n) { if (fields[pr].len) memcpy((char *)s + fields[pr].off, (const char *)(fields[pr].inh ? c->up : initial(c->p)) + fields[pr].off, fields[pr].len); return; } t = o.t; n = o.n; }
    if (n < 1) return;
    if (n == 1 && t[0].t == TK_IDENT) {
        const Style *from = NULL;
        switch (t[0].kw) { case K_inherit: from = c->up; break; case K_initial: from = initial(c->p); break; case K_unset: case K_revert: case K_revert_layer: from = fields[pr].inh ? c->up : initial(c->p); break; }
        if (from) {
            if (pr == P_all) return;
            memcpy((char *)s + fields[pr].off, (const char *)from + fields[pr].off, fields[pr].len);
            if (pr == P_background) { s->bgimg = from->bgimg; s->grad = from->grad; }
            if (pr == P_border) memcpy(s->bc, from->bc, sizeof s->bc);
            if (pr >= P_border_top && pr <= P_border_left) { k = pr - P_border_top; s->bs[k] = from->bs[k]; s->bc[k] = from->bc[k]; }
            return;
        }
    }
    int kw = t[0].t == TK_IDENT ? t[0].kw : 0;
    Len l;
    float f;
    u32 col;
    switch (pr) {
    case P_display:
        switch (kw) {
        case K_none: k = D_NONE; break; case K_inline: k = D_INLINE; break; case K_block: k = D_BLOCK; break; case K_list_item: k = D_LIST_ITEM; break; case K_inline_block: k = D_INLINE_BLOCK; break; case K_flex: case K_w_flex: case K_w_box: k = D_FLEX; break;
        case K_inline_flex: case K_w_inline_flex: case K_w_inline_box: k = D_INLINE_FLEX; break; case K_grid: k = D_GRID; break; case K_inline_grid: k = D_INLINE_GRID; break; case K_table: k = D_TABLE; break; case K_inline_table: k = D_INLINE_TABLE; break;
        case K_table_row_group: k = D_ROW_GROUP; break; case K_table_header_group: k = D_HEAD_GROUP; break; case K_table_footer_group: k = D_FOOT_GROUP; break; case K_table_row: k = D_ROW; break; case K_table_cell: k = D_CELL; break; case K_table_caption: k = D_CAPTION; break;
        case K_table_column: k = D_COL; break; case K_table_column_group: k = D_COL_GROUP; break; case K_contents: k = D_CONTENTS; break; case K_flow_root: k = D_FLOW_ROOT; break; default: return;
        }
        if (n > 1 && k == D_INLINE && t[1].t == TK_IDENT) k = t[1].kw == K_flex ? D_INLINE_FLEX : t[1].kw == K_grid ? D_INLINE_GRID : t[1].kw == K_flow_root ? D_INLINE_BLOCK : k;
        s->display = (u8)k; return;
    case P_position: k = kw == K_static_ ? POS_STATIC : kw == K_relative ? POS_REL : kw == K_absolute ? POS_ABS : kw == K_fixed ? POS_FIXED : kw == K_sticky || kw == K_w_sticky ? POS_STICKY : -1; if (k >= 0) s->pos = (u8)k; return;
    case P_float: if (kw) s->flt = kw == K_left ? 1 : kw == K_right ? 2 : istarts(t[0].s, "inline-s") ? 1 : 0; else if (t[0].t == TK_IDENT) s->flt = istarts(t[0].s, "inline-start") ? 1 : istarts(t[0].s, "inline-end") ? 2 : 0; return;
    case P_clear: s->clear = kw == K_left ? 1 : kw == K_right ? 2 : kw == K_both ? 3 : 0; return;
    case P_overflow: k = overflow_kw(kw); if (k >= 0) { s->ovx = s->ovy = (u8)k; if (n > 1 && (k = overflow_kw(t[1].kw)) >= 0) s->ovy = (u8)k; } return;
    case P_overflow_x: if ((k = overflow_kw(kw)) >= 0) s->ovx = (u8)k; return;
    case P_overflow_y: if ((k = overflow_kw(kw)) >= 0) s->ovy = (u8)k; return;
    case P_box_sizing: s->border_box = kw == K_border_box; return;
    case P_vertical_align:
        switch (kw) { case K_baseline: s->valign = VA_BASE; return; case K_sub: s->valign = VA_SUB; return; case K_super: s->valign = VA_SUPER; return; case K_top: s->valign = VA_TOP; return; case K_text_top: s->valign = VA_TTOP; return; case K_middle: s->valign = VA_MIDDLE; return; case K_bottom: s->valign = VA_BOTTOM; return; case K_text_bottom: s->valign = VA_TBOTTOM; return; }
        if (len_at(c, t, &i, n, &l)) { s->valign = VA_LEN; s->valign_len = l; }
        return;
    case P_width: case P_inline_size: if (size_at(c, t, &i, n, &l)) s->w = l; return;
    case P_height: case P_block_size: if (size_at(c, t, &i, n, &l)) s->h = l; return;
    case P_min_width: case P_min_inline: if (size_at(c, t, &i, n, &l)) s->minw = l; return;
    case P_max_width: case P_max_inline: if (size_at(c, t, &i, n, &l)) s->maxw = l; return;
    case P_min_height: if (size_at(c, t, &i, n, &l)) s->minh = l; return;
    case P_max_height: if (size_at(c, t, &i, n, &l)) s->maxh = l; return;
    case P_margin: sides(c, t, n, s->mar, 1); return;
    case P_margin_top: case P_margin_right: case P_margin_bottom: case P_margin_left: if (size_at(c, t, &i, n, &l)) s->mar[pr - P_margin_top] = l; return;
    case P_margin_bs: if (size_at(c, t, &i, n, &l)) s->mar[0] = l; return;
    case P_margin_be: if (size_at(c, t, &i, n, &l)) s->mar[2] = l; return;
    case P_margin_is: if (size_at(c, t, &i, n, &l)) s->mar[s->rtl ? 1 : 3] = l; return;
    case P_margin_ie: if (size_at(c, t, &i, n, &l)) s->mar[s->rtl ? 3 : 1] = l; return;
    case P_margin_block: pair(c, t, n, &s->mar[0], &s->mar[2]); return;
    case P_margin_inline: pair(c, t, n, &s->mar[s->rtl ? 1 : 3], &s->mar[s->rtl ? 3 : 1]); return;
    case P_padding: sides(c, t, n, s->pad, 0); return;
    case P_padding_top: case P_padding_right: case P_padding_bottom: case P_padding_left: if (len_at(c, t, &i, n, &l)) s->pad[pr - P_padding_top] = l; return;
    case P_padding_bs: if (len_at(c, t, &i, n, &l)) s->pad[0] = l; return;
    case P_padding_be: if (len_at(c, t, &i, n, &l)) s->pad[2] = l; return;
    case P_padding_is: if (len_at(c, t, &i, n, &l)) s->pad[s->rtl ? 1 : 3] = l; return;
    case P_padding_ie: if (len_at(c, t, &i, n, &l)) s->pad[s->rtl ? 3 : 1] = l; return;
    case P_padding_block: pair(c, t, n, &s->pad[0], &s->pad[2]); return;
    case P_padding_inline: pair(c, t, n, &s->pad[s->rtl ? 1 : 3], &s->pad[s->rtl ? 3 : 1]); return;
    case P_inset: sides(c, t, n, s->inset, 1); return;
    case P_top: case P_right: case P_bottom: case P_left: if (size_at(c, t, &i, n, &l)) s->inset[pr - P_top] = l; return;
    case P_inset_block: pair(c, t, n, &s->inset[0], &s->inset[2]); return;
    case P_inset_inline: pair(c, t, n, &s->inset[3], &s->inset[1]); return;
    case P_border: border_side(c, t, n, 0, 1); return;
    case P_border_top: case P_border_right: case P_border_bottom: case P_border_left: border_side(c, t, n, pr - P_border_top, 0); return;
    case P_border_bs: border_side(c, t, n, 0, 0); return; case P_border_be: border_side(c, t, n, 2, 0); return; case P_border_is: border_side(c, t, n, 3, 0); return; case P_border_ie: border_side(c, t, n, 1, 0); return;
    case P_border_width: { float w[4]; k = 0; while (i < n && k < 4 && bwidth(c, t, &i, n, &w[k])) k++; if (k) for (int q = 0; q < 4; q++) s->bw[q] = w[four(k, q)]; return; }
    case P_border_top_width: case P_border_right_width: case P_border_bottom_width: case P_border_left_width: bwidth(c, t, &i, n, &s->bw[border_idx(pr, P_border_top_width)]); return;
    case P_border_style: { int w[4]; k = 0; while (i < n && k < 4 && (w[k] = bstyle(t[i].kw)) >= 0) { k++; i++; } if (k) for (int q = 0; q < 4; q++) s->bs[q] = (u8)w[four(k, q)]; return; }
    case P_border_top_style: case P_border_right_style: case P_border_bottom_style: case P_border_left_style: if ((k = bstyle(kw)) >= 0) s->bs[border_idx(pr, P_border_top_style)] = (u8)k; return;
    case P_border_color: { u32 w[4]; k = 0; while (i < n && k < 4 && color_at(c, t, &i, n, &w[k], 0)) k++; if (k) for (int q = 0; q < 4; q++) s->bc[q] = w[four(k, q)]; return; }
    case P_border_top_color: case P_border_right_color: case P_border_bottom_color: case P_border_left_color: color_at(c, t, &i, n, &s->bc[border_idx(pr, P_border_top_color)], 0); return;
    case P_border_radius: { int e = 0; while (e < n && !(t[e].t == TK_DELIM && t[e].ch == '/')) e++; sides(c, t, e, s->radius, 0); return; }
    case P_border_tl: case P_border_tr: case P_border_br: case P_border_bl: len_at(c, t, &i, n, &s->radius[pr - P_border_tl]); return;
    case P_gap: if (kw == K_normal) { memset(&s->gap_r, 0, sizeof l); s->gap_r.k = L_LEN; s->gap_c = s->gap_r; } else pair(c, t, n, &s->gap_r, &s->gap_c); return;
    case P_row_gap: len_at(c, t, &i, n, &s->gap_r); return;
    case P_column_gap: if (kw == K_normal) { memset(&s->gap_c, 0, sizeof l); s->gap_c.k = L_LEN; } else len_at(c, t, &i, n, &s->gap_c); return;
    case P_flex: {
        float g[2] = { 1, 1 };
        int gn = 0, have = 0;
        Len b;
        memset(&b, 0, sizeof b); b.k = L_LEN;
        if (kw == K_none) { s->grow = s->shrink = 0; s->basis.k = L_AUTO; return; }
        if (kw == K_auto && n == 1) { s->grow = s->shrink = 1; memset(&s->basis, 0, sizeof b); return; }
        while (i < n) { if (gn < 2 && num_at(c, t, &i, n, &f)) { g[gn++] = f; continue; } if (t[i].kw == K_content) { memset(&b, 0, sizeof b); have = 1; i++; continue; } if (!size_at(c, t, &i, n, &b)) return; have = 1; }
        s->grow = fmax2(0, g[0]); s->shrink = fmax2(0, g[1]); s->basis = b;
        if (!have) { memset(&s->basis, 0, sizeof b); s->basis.k = L_LEN; s->basis.pct = 0; }
        return;
    }
    case P_flex_grow: if (num_at(c, t, &i, n, &f) && f >= 0) s->grow = f; return;
    case P_flex_shrink: if (num_at(c, t, &i, n, &f) && f >= 0) s->shrink = f; return;
    case P_flex_basis: if (kw == K_content) memset(&s->basis, 0, sizeof l); else size_at(c, t, &i, n, &s->basis); return;
    case P_flex_flow: case P_flex_direction: case P_flex_wrap:
        for (; i < n; i++) switch (t[i].kw) { case K_row: s->fdir = 0; break; case K_row_reverse: s->fdir = 1; break; case K_column: s->fdir = 2; break; case K_column_reverse: s->fdir = 3; break; case K_nowrap: s->fwrap = 0; break; case K_wrap: s->fwrap = 1; break; case K_wrap_reverse: s->fwrap = 2; break; }
        return;
    case P_order: if (num_at(c, t, &i, n, &f)) s->order = (int)f; return;
    case P_justify_content: if ((k = align_kw(t, &i, n)) >= 0) s->justify = (u8)k; return;
    case P_align_items: if ((k = align_kw(t, &i, n)) >= 0) s->aitems = (u8)k; return;
    case P_align_self: if ((k = align_kw(t, &i, n)) >= 0) s->aself = (u8)k; return;
    case P_align_content: if ((k = align_kw(t, &i, n)) >= 0) s->acontent = (u8)k; return;
    case P_justify_items: if ((k = align_kw(t, &i, n)) >= 0) s->jitems = (u8)k; return;
    case P_justify_self: if ((k = align_kw(t, &i, n)) >= 0) s->jself = (u8)k; return;
    case P_place_items: if ((k = align_kw(t, &i, n)) >= 0) { s->aitems = s->jitems = (u8)k; if (i < n && (k = align_kw(t, &i, n)) >= 0) s->jitems = (u8)k; } return;
    case P_place_content: if ((k = align_kw(t, &i, n)) >= 0) { s->acontent = s->justify = (u8)k; if (i < n && (k = align_kw(t, &i, n)) >= 0) s->justify = (u8)k; } return;
    case P_place_self: if ((k = align_kw(t, &i, n)) >= 0) { s->aself = s->jself = (u8)k; if (i < n && (k = align_kw(t, &i, n)) >= 0) s->jself = (u8)k; } return;
    case P_grid_cols: s->cols = tracks(c, t, n); return;
    case P_grid_rows: s->rows = tracks(c, t, n); return;
    case P_grid_auto_cols: s->acols = tracks(c, t, n); return;
    case P_grid_auto_rows: s->arows = tracks(c, t, n); return;
    case P_grid_areas: s->areas = areas(c, t, n); return;
    case P_grid_template: case P_grid: {
        int e = 0, str = 0;
        while (e < n && !(t[e].t == TK_DELIM && t[e].ch == '/')) { str |= t[e].t == TK_STR; e++; }
        s->cols = s->rows = NULL; s->areas = NULL;
        if (str) {
            s->areas = areas(c, t, e);
            Tok *r = aa(c->a, (size_t)(e * 2 + 2) * sizeof *r);          /* the row sizes stand between the strings */
            int rn = 0;
            for (int q = 0; q < e; q++) if (t[q].t == TK_STR) { if (q + 1 < e && t[q + 1].t != TK_STR && t[q + 1].t != TK_LB) { int d2 = 0; do { q++; r[rn++] = t[q]; if (t[q].t == TK_FUNC) d2++; else if (t[q].t == TK_RP) d2--; } while (q + 1 < e && d2); } else { memset(&r[rn], 0, sizeof *r); r[rn].t = TK_IDENT; r[rn].s = "auto"; r[rn].n = 4; r[rn++].kw = K_auto; } }
            s->rows = tracks(c, r, rn);
        } else s->rows = tracks(c, t, e);
        if (e < n) s->cols = tracks(c, t + e + 1, n - e - 1);
        return;
    }
    case P_grid_area: {
        short v[4] = { 0, 0, 0, 0 };
        int q = 0, b = 0;
        s->garea = 0;
        for (int e = 0; e <= n && q < 4; e++) if (e == n || (t[e].t == TK_DELIM && t[e].ch == '/')) { v[q++] = grid_line(c, t + b, e - b); b = e + 1; }
        s->gr0 = v[0]; s->gc0 = v[1]; s->gr1 = v[2]; s->gc1 = v[3];
        return;
    }
    case P_grid_column: grid_pair(c, t, n, &s->gc0, &s->gc1); return;
    case P_grid_row: grid_pair(c, t, n, &s->gr0, &s->gr1); return;
    case P_grid_column_start: s->gc0 = grid_line(c, t, n); return; case P_grid_column_end: s->gc1 = grid_line(c, t, n); return;
    case P_grid_row_start: s->gr0 = grid_line(c, t, n); return; case P_grid_row_end: s->gr1 = grid_line(c, t, n); return;
    case P_grid_auto_flow: s->gflow = kw == K_column; return;
    case P_table_layout: s->fixed_table = kw == K_fixed; return;
    case P_z_index: if (kw == K_auto) { s->has_z = 0; s->z = 0; } else if (num_at(c, t, &i, n, &f)) { s->has_z = 1; s->z = (int)f; } return;
    case P_aspect_ratio: s->aspect = 0; if (kw == K_auto) i = 1; if (i < n && num_at(c, t, &i, n, &f) && f > 0) { float g = 1; if (i + 1 < n && t[i].ch == '/') { i++; if (!num_at(c, t, &i, n, &g) || g <= 0) return; } s->aspect = f / g; } return;
    case P_content: s->content = content(c, t, n); return;
    case P_counter_reset: s->counter_reset = kw == K_none || !t[0].s ? 0 : name_of(&c->p->names, t[0].s, t[0].n); return;
    case P_counter_increment: s->counter_inc = kw == K_none || !t[0].s ? 0 : name_of(&c->p->names, t[0].s, t[0].n); s->counter_inc_n = n > 1 && t[1].t == TK_NUM ? (int)t[1].v : 1; return;
    case P_background: background(c, t, n); return;
    case P_background_color: if (color_at(c, t, &i, n, &col, 0)) s->bg = col; return;
    case P_background_image: { Image *im = NULL; Grad *g = NULL; s->bgimg = NULL; s->grad = NULL; while (i < n) { if (image_at(c, t, &i, n, &im, &g) && (im || g)) { s->bgimg = im; s->grad = g; break; } i = layer_end(t, i, n) + 1; } return; }
    case P_background_repeat: if ((k = bgrep(kw)) >= 0) { s->bgrep = (u8)k; if (n > 1 && t[1].t == TK_IDENT) { int k2 = bgrep(t[1].kw); if (k2 >= 0) s->bgrep = (u8)(k == 3 ? (k2 == 3 ? 3 : 2) : k2 == 3 ? 1 : 0); } } return;
    case P_background_position: bg_pos(c, t, &i, n, &s->bgx, &s->bgy); return;
    case P_background_size: bg_size(c, t, &i, layer_end(t, 0, n)); return;
    case P_background_clip: case P_w_background_clip: s->bgclip = kw == K_text; return;
    case P_opacity: { Val v = value(c, t, &i, n); if (v.kind) { f = v.kind == 2 ? v.pct / 100 : v.v; s->opacity = f < 0 ? 0 : f > 1 ? 1 : f; } return; }
    case P_box_shadow: {
        if (kw == K_none) { s->has_shadow = 0; return; }
        float v[4] = { 0, 0, 0, 0 };
        int m = 0, e = layer_end(t, 0, n), in = 0;
        col = CURCOL;
        while (i < e) { if (t[i].kw == K_inset && t[i].t == TK_IDENT) { in = 1; i++; continue; } if (color_at(c, t, &i, e, &col, 0)) continue; if (m < 4) { v[m] = px_abs(c, t, &i, e, &ok); if (ok) { m++; continue; } } return; }
        if (m < 2) return;
        s->has_shadow = 1; s->shadow_in = (u8)in; s->shx = v[0]; s->shy = v[1]; s->shblur = fmin2(fmax2(0, v[2]), 60); s->shspread = v[3]; s->shc = col;
        return;
    }
    case P_outline: { s->olw = 3; s->ols = 0; s->olc = CURCOL; while (i < n) { if (t[i].t == TK_IDENT && t[i].kw == K_auto) { s->ols = BS_SOLID; s->olw = 1; i++; } else if (t[i].t == TK_IDENT && bstyle(t[i].kw) >= 0) s->ols = (u8)bstyle(t[i++].kw); else if (!bwidth(c, t, &i, n, &s->olw) && !color_at(c, t, &i, n, &s->olc, 0)) i++; } return; }
    case P_outline_width: bwidth(c, t, &i, n, &s->olw); return;
    case P_outline_style: if (kw == K_auto) s->ols = BS_SOLID; else if ((k = bstyle(kw)) >= 0) s->ols = (u8)k; return;
    case P_outline_color: color_at(c, t, &i, n, &s->olc, 0); return;
    case P_outline_offset: f = px_abs(c, t, &i, n, &ok); if (ok) s->olo = f; return;
    case P_object_fit: s->objfit = kw == K_contain ? 1 : kw == K_cover ? 2 : kw == K_none ? 3 : kw == K_scale_down ? 4 : 0; return;
    case P_object_position: bg_pos(c, t, &i, n, &s->objx, &s->objy); return;
    case P_transform: transform(c, t, n); return;
    case P_translate: if (len_at(c, t, &i, n, &s->tx) && i < n) len_at(c, t, &i, n, &s->ty); return;
    case P_appearance: case P_w_appearance: s->appearance_none = kw == K_none; return;
    case P_line_clamp: s->line_clamp = kw == K_none ? 0 : t[0].t == TK_NUM && t[0].v >= 1 ? t[0].v : 0; return;
    case P_color: if (color_at(c, t, &i, n, &col, 0)) s->color = col == CURCOL ? c->up->color : col; return;
    case P_font: {
        int have = 0, it = 0, wt = 400, sc = 0;
        if (n == 1 && kw) { switch (kw) { case K_caption: case K_icon: case K_menu: case K_message_box: case K_small_caption: case K_status_bar: s->font_px = zpx(c->p, 13); s->family = WEB_SANS; s->weight = 400; s->italic = 0; s->line_k = 0; return; } }
        while (i < n && !have) {
            if (t[i].t == TK_IDENT) {
                switch (t[i].kw) { case K_italic: case K_oblique: it = 1; i++; continue; case K_bold: wt = 700; i++; continue; case K_bolder: wt = 700; i++; continue; case K_lighter: wt = 300; i++; continue; case K_normal: i++; continue; case K_small_caps: sc = 1; i++; continue; }
            } else if (t[i].t == TK_NUM && t[i].v >= 1 && t[i].v <= 1000 && !(i + 1 < n && t[i + 1].ch == '/')) { wt = (int)t[i++].v; continue; }
            f = font_size(c, t, &i, n, &ok);
            if (!ok) return;
            have = 1;
            s->font_px = f; s->italic = (u8)it; s->weight = (short)wt; s->small_caps = (u8)sc; s->line_k = 0;
            if (i < n && t[i].t == TK_DELIM && t[i].ch == '/') { i++; if (i < n) line_height(c, t, &i, n); }
        }
        if (have && (k = family(t, i, n)) >= 0) s->family = (u8)k; else if (have) s->family = WEB_SANS;
        return;
    }
    case P_font_size: f = font_size(c, t, &i, n, &ok); if (ok) s->font_px = f; return;
    case P_font_weight:
        if (kw == K_bold) s->weight = 700; else if (kw == K_normal) s->weight = 400; else if (kw == K_bolder) s->weight = c->up->weight < 350 ? 400 : c->up->weight < 550 ? 700 : 900; else if (kw == K_lighter) s->weight = c->up->weight < 550 ? 100 : c->up->weight < 750 ? 400 : 700;
        else if (t[0].t == TK_NUM && t[0].v >= 1 && t[0].v <= 1000) s->weight = (short)t[0].v;
        return;
    case P_font_style: s->italic = kw == K_italic || kw == K_oblique; return;
    case P_font_family: k = family(t, 0, n); s->family = (u8)(k >= 0 ? k : WEB_SANS); return;
    case P_font_variant: case P_font_variant_caps: s->small_caps = kw == K_small_caps; return;
    case P_line_height: line_height(c, t, &i, n); return;
    case P_letter_spacing: if (kw == K_normal) s->letter = 0; else { f = px_abs(c, t, &i, n, &ok); if (ok) s->letter = f; } return;
    case P_word_spacing: if (kw == K_normal) s->word = 0; else { f = px_abs(c, t, &i, n, &ok); if (ok) s->word = f; } return;
    case P_text_align: k = kw == K_start ? AL_START : kw == K_left ? AL_LEFT : kw == K_right ? AL_RIGHT : kw == K_center ? AL_CENTER : kw == K_w_center ? 0x10 | AL_CENTER : kw == K_justify ? AL_JUSTIFY : kw == K_end ? AL_END : kw == K_match_parent ? c->up->align : -1; if (k >= 0) s->align = (u8)k; else if (t[0].t == TK_IDENT && ieq(t[0].s, "-webkit-right")) s->align = 0x10 | AL_RIGHT; return;
    case P_text_indent: if (len_at(c, t, &i, n, &l)) s->indent = len_px(&l, (float)c->p->vw); return;
    case P_text_transform: s->transform = kw == K_uppercase ? 1 : kw == K_lowercase ? 2 : kw == K_capitalize ? 3 : 0; return;
    case P_text_decoration: decor(c, t, n, 1); return;
    case P_text_decoration_line: decor(c, t, n, 0); return;
    case P_text_decoration_color: color_at(c, t, &i, n, &s->decor_c, 0); return;
    case P_white_space: k = kw == K_normal ? WS_NORMAL : kw == K_pre ? WS_PRE : kw == K_nowrap ? WS_NOWRAP : kw == K_pre_wrap || kw == K_break_spaces ? WS_PRE_WRAP : kw == K_pre_line ? WS_PRE_LINE : -1; if (k >= 0) s->wspace = (u8)k; return;
    case P_text_wrap: if (kw == K_nowrap && s->wspace == WS_NORMAL) s->wspace = WS_NOWRAP; else if (kw == K_wrap && s->wspace == WS_NOWRAP) s->wspace = WS_NORMAL; return;
    case P_direction: s->rtl = kw == K_rtl; return;
    case P_unicode_bidi: s->unicode_bidi = kw == K_isolate || kw == K_plaintext ? 1 : kw == K_bidi_override || kw == K_isolate_override ? 2 : kw == K_embed ? 3 : 0; return;
    case P_list_style: for (s->list = LS_DISC, s->list_pos = 0; i < n; i++) { if (t[i].kw == K_inside) s->list_pos = 1; else if (t[i].kw == K_outside) s->list_pos = 0; else if ((k = list_type(&t[i])) >= 0) s->list = (u8)k; } return;
    case P_list_style_type: if ((k = list_type(&t[0])) >= 0) s->list = (u8)k; else if (t[0].t == TK_STR) s->list = LS_NONE; return;
    case P_list_style_position: s->list_pos = kw == K_inside; return;
    case P_visibility: s->visible = kw == K_visible; return;
    case P_cursor: for (i = n - 1; i >= 0; i--) if (t[i].t == TK_IDENT) { s->cursor = (u8)cur_kw(t[i].kw); break; } return;
    case P_word_break: s->wrap_any = kw == K_break_all ? 2 : kw == K_break_word ? 1 : 0; return;
    case P_overflow_wrap: case P_word_wrap: s->wrap_any = kw == K_break_word || kw == K_anywhere ? (s->wrap_any == 2 ? 2 : 1) : 0; return;
    case P_border_collapse: s->collapse = kw == K_collapse; return;
    case P_border_spacing: f = px_abs(c, t, &i, n, &ok); if (ok) { s->spacing_x = s->spacing_y = f; if (i < n) { f = px_abs(c, t, &i, n, &ok); if (ok) s->spacing_y = f; } } return;
    case P_caption_side: s->caption_side = kw == K_bottom; return;
    case P_user_select: case P_w_user_select: s->user_select = kw == K_none; return;
    case P_pointer_events: s->pointer_none = kw == K_none; return;
    }
}

/* ---- old presentational attributes -------------------------------------------------------------------- */
static int html_len(Cx *c, const char *v, Len *o)
{
    const char *e;
    if (!v) return 0;
    while (is_ws((u8)*v)) v++;
    double d = parse_double(v, &e);
    if (e == v || d < 0) return 0;
    memset(o, 0, sizeof *o); o->k = L_LEN;
    if (*e == '%') o->pct = (float)d; else o->v = zpx(c->p, (float)fmin(d, 1e6));
    return 1;
}
static void hints(Cx *c, Node *n)
{
    Style *s = c->s;
    const char *v;
    Len l;
    u32 col;
    int nm = n->name;
    if (n->ns) { if (nm == N_svg) { if (html_len(c, attr(n, N_width), &l)) s->w = l; if (html_len(c, attr(n, N_height), &l)) s->h = l; } return; }
    if (!n->nattrs && nm != N_td && nm != N_th) return;
    if (nm == N_table || nm == N_td || nm == N_th || nm == N_tr || nm == N_tbody || nm == N_thead || nm == N_tfoot || nm == N_col || nm == N_colgroup || nm == N_body) {
        if (nm != N_body && html_len(c, attr(n, N_width), &l) && (l.v > 0 || l.pct > 0)) s->w = l;
        if (nm != N_body && nm != N_col && html_len(c, attr(n, N_height), &l) && (l.v > 0 || l.pct > 0)) s->h = l;
        if ((v = attr(n, N_bgcolor)) && css_color(v, &col)) s->bg = col;
        if ((v = attr(n, N_background)) && *v) { char *u = page_resolve(c->p, v); if (u) { s->bgimg = image_get(c->p, u); wf(&c->p->mem, u); } }
    }
    if (nm == N_body && (v = attr(n, N_text)) && css_color(v, &col)) s->color = col;
    if (nm == N_td || nm == N_th) {
        if (attr(n, N_nowrap)) s->wspace = WS_NOWRAP;
        for (Node *t = n->parent; t; t = t->parent) if (t->name == N_table) {
            const char *e;
            if ((v = attr(t, N_cellpadding))) { double d = parse_double(v, &e); if (e != v && d >= 0 && d < 1000) for (int i = 0; i < 4; i++) { s->pad[i].v = zpx(c->p, (float)d); s->pad[i].pct = 0; } }
            if ((v = attr(t, N_border)) && parse_double(v, &e) != 0) for (int i = 0; i < 4; i++) { s->bw[i] = zpx(c->p, 1); s->bs[i] = BS_INSET; s->bc[i] = 0xFF808080u; }
            break;
        }
    }
    if (nm == N_table) {
        const char *e;
        if ((v = attr(n, N_cellspacing))) { double d = parse_double(v, &e); if (e != v && d >= 0 && d < 1000) s->spacing_x = s->spacing_y = zpx(c->p, (float)d); }
        if ((v = attr(n, N_border))) { double d = parse_double(v, &e); if (e == v) d = 1; if (d > 100) d = 100; if (d > 0) for (int i = 0; i < 4; i++) { s->bw[i] = zpx(c->p, (float)d); s->bs[i] = BS_OUTSET; s->bc[i] = 0xFF808080u; } }
    }
    if ((v = attr(n, N_align))) {
        int a = ieq(v, "left") ? AL_LEFT : ieq(v, "right") ? AL_RIGHT : ieq(v, "center") || ieq(v, "middle") ? AL_CENTER : ieq(v, "justify") ? AL_JUSTIFY : -1;
        if (nm == N_table) { if (a == AL_CENTER) { s->mar[1].k = s->mar[3].k = L_AUTO; } else if (a == AL_LEFT || a == AL_RIGHT) s->flt = a == AL_LEFT ? 1 : 2; }
        else if (nm == N_img || nm == N_iframe || nm == N_object || nm == N_input) { if (a == AL_LEFT || a == AL_RIGHT) s->flt = a == AL_LEFT ? 1 : 2; else if (a == AL_CENTER) s->valign = VA_MIDDLE; else if (ieq(v, "top")) s->valign = VA_TOP; }
        else if (a >= 0 && (nm == N_div || nm == N_p || nm == N_td || nm == N_th || nm == N_tr || nm == N_tbody || nm == N_thead || nm == N_tfoot || nm == N_h1 || nm == N_h2 || nm == N_h3 || nm == N_h4 || nm == N_h5 || nm == N_h6)) s->align = (u8)(a == AL_JUSTIFY ? a : 0x10 | a);
        else if (nm == N_hr) { if (a == AL_LEFT) memset(&s->mar[3], 0, sizeof l), s->mar[3].k = L_LEN; if (a == AL_RIGHT) memset(&s->mar[1], 0, sizeof l), s->mar[1].k = L_LEN; }
    }
    if ((v = attr(n, N_valign))) s->valign = ieq(v, "top") ? VA_TOP : ieq(v, "bottom") ? VA_BOTTOM : ieq(v, "baseline") ? VA_BASE : VA_MIDDLE;
    if (nm == N_img || nm == N_iframe || nm == N_video || nm == N_canvas || nm == N_object || nm == N_embed || nm == N_hr || nm == N_input || nm == N_svg) {
        const char *wv = attr(n, N_width), *hv = attr(n, N_height);
        if (nm == N_input && input_kind(n) != IN_IMAGE) wv = hv = NULL;
        if (html_len(c, wv, &l)) s->w = l;
        if (nm != N_hr && html_len(c, hv, &l)) s->h = l;
        if (nm == N_img && wv && hv) { double a = atof(wv), b = atof(hv); if (a > 0 && b > 0 && !strchr(wv, '%') && !strchr(hv, '%')) s->aspect = (float)(a / b); }
        if (nm == N_hr && (v = attr(n, N_size))) { int z = atoi(v); if (z > 1 && z < 200) { s->h.k = L_LEN; s->h.v = zpx(c->p, (float)(z - 2)); } }
        if (nm == N_hr && (v = attr(n, N_color)) && css_color(v, &col)) { s->bg = col; for (int i = 0; i < 4; i++) { s->bc[i] = col; s->bs[i] = BS_SOLID; } }
        if (nm == N_img && (v = attr(n, N_border)) && atoi(v) > 0 && atoi(v) < 100) for (int i = 0; i < 4; i++) { s->bw[i] = zpx(c->p, (float)atoi(v)); s->bs[i] = BS_SOLID; }
    }
    if (nm == N_font) {
        if ((v = attr(n, N_color)) && css_color(v, &col)) s->color = col;
        if ((v = attr(n, N_size)) && *v) { static const float fs[] = { 10, 10, 13, 16, 18, 24, 32, 48 }; int z = atoi(v); if (*v == '+' || *v == '-') z += 3; z = z < 1 ? 1 : z > 7 ? 7 : z; s->font_px = zpx(c->p, fs[z]); }
        if ((v = attr(n, N_face))) { Tok q; memset(&q, 0, sizeof q); q.t = TK_STR; q.s = v; int k = family(&q, 0, 1); s->family = (u8)(k >= 0 ? k : WEB_SANS); }
    }
    if ((nm == N_ol || nm == N_ul || nm == N_li) && (v = attr(n, N_type))) {
        if (!strcmp(v, "a")) s->list = LS_LALPHA; else if (!strcmp(v, "A")) s->list = LS_UALPHA; else if (!strcmp(v, "i")) s->list = LS_LROMAN; else if (!strcmp(v, "I")) s->list = LS_UROMAN; else if (!strcmp(v, "1")) s->list = LS_DECIMAL;
        else if (ieq(v, "disc")) s->list = LS_DISC; else if (ieq(v, "circle")) s->list = LS_CIRCLE; else if (ieq(v, "square")) s->list = LS_SQUARE; else if (ieq(v, "none")) s->list = LS_NONE;
    }
    if (nm == N_br && (v = attr(n, N_clear))) s->clear = ieq(v, "left") ? 1 : ieq(v, "right") ? 2 : 3;
    if (nm == N_textarea || (nm == N_input && attr(n, N_size))) {
        v = attr(n, nm == N_textarea ? N_cols : N_size);
        (void)v;                                           /* layout.c counts the columns (it knows the font) */
    }
}

/* ---- finding the rules ----------------------------------------------------------------------------------- */
typedef struct RuleRef { Rule *r; int next, origin, order; } RuleRef;
typedef struct RuleIndex { RuleRef *ref; int n, cap, names, any; int *head[3]; } RuleIndex;
static void index_free(Page *p) { RuleIndex *x = p->index; if (!x) return; for (int i = 0; i < 3; i++) wf(&p->mem, x->head[i]); wf(&p->mem, x->ref); wf(&p->mem, x); p->index = NULL; }
static void index_sheet(Page *p, RuleIndex *x, Sheet *sh)
{
    if (sh->disabled || !css_media_ok(p, sh->media)) return;
    for (int i = 0; i < sh->nrules; i++) {
        Rule *r = &sh->rules[i];
        if (r->media && !css_media_ok(p, r->media)) continue;
        GROW(&p->mem, x->ref, x->n, x->cap);
        RuleRef *f = &x->ref[x->n];
        f->r = r; f->origin = sh->origin; f->order = x->n;
        Comp *c = r->sel->right;
        int kind = 3, name = 0;
        for (int k = 0; k < c->n; k++) { int t = c->s[k].k, q = t == S_ID ? 0 : t == S_CLASS ? 1 : t == S_TAG ? 2 : 3; if (q < kind) { kind = q; name = c->s[k].name; } }
        int *h = kind < 3 && name < x->names ? &x->head[kind][name] : &x->any;
        f->next = *h; *h = x->n + 1;
        x->n++;
    }
}
static void index_build(Page *p)
{
    index_free(p);
    RuleIndex *x = p->index = wa(&p->mem, sizeof *x);
    if (!p->ua) p->ua = css_parse(p, ua_css, (int)sizeof ua_css - 1, NULL, 0);
    x->names = p->names.n;
    for (int i = 0; i < 3; i++) x->head[i] = wan(&p->mem, (size_t)x->names, sizeof(int));
    index_sheet(p, x, p->ua);
    for (Sheet *s = p->sheets; s; s = s->next) index_sheet(p, x, s);
    p->dirty_rules = 0;
}
typedef struct { u64 key; Decl *d; int n; } Hit_;
typedef struct { Hit_ *h; int n, cap; } Hits;
static void collect(Page *p, Node *n, int at, Hits *h, Hits *bef, Hits *aft)
{
    RuleIndex *x = p->index;
    for (; at; at = x->ref[at - 1].next) {
        RuleRef *f = &x->ref[at - 1];
        Rule *r = f->r;
        if (!comp_match(p, r->sel->right, n, NULL)) continue;
        Hits *o = r->sel->pseudo == 1 ? bef : r->sel->pseudo == 2 ? aft : h;
        if (o->n >= 4000) continue;
        GROW(&p->mem, o->h, o->n, o->cap);
        o->h[o->n].key = (u64)f->origin << 60 | (u64)(r->spec & 0xFFFFFFF) << 30 | (u64)(f->order & 0x3FFFFFFF);
        o->h[o->n].d = r->decl; o->h[o->n++].n = r->ndecl;
    }
}
static int hit_cmp(const void *a, const void *b) { u64 x = ((const Hit_ *)a)->key, y = ((const Hit_ *)b)->key; return x < y ? -1 : x > y; }
static void sort_hits(Hits *h)
{
    if (h->n > 24) { qsort(h->h, (size_t)h->n, sizeof *h->h, hit_cmp); return; }
    for (int i = 1; i < h->n; i++) { Hit_ v = h->h[i]; int k = i; while (k && h->h[k - 1].key > v.key) { h->h[k] = h->h[k - 1]; k--; } h->h[k] = v; }
}
static void inherit(Page *p, Style *s, const Style *up)
{
    *s = *initial(p);
    memcpy(s, up, offsetof(Style, display));               /* the inherited part comes first */
    s->decor = 0; s->decor_c = CURCOL;
}
void style_init_root(Page *p, Style *s) { *s = *initial(p); }
void style_anon(Style *o, const Style *up, int display)
{
    memset(o, 0, sizeof *o);
    memcpy(o, up, offsetof(Style, display));
    o->display = (u8)display; o->shrink = 1; o->opacity = 1; o->aself = o->jself = JC_AUTO;
    for (int i = 0; i < 4; i++) { o->mar[i].k = L_LEN; o->pad[i].k = L_LEN; o->radius[i].k = L_LEN; }
    o->maxw.k = o->maxh.k = L_NONE; o->tx.k = o->ty.k = L_LEN; o->gap_r.k = o->gap_c.k = L_LEN;
}
static int is_custom(const Decl *d) { return d->prop == P_CUSTOM; }
static void custom_props(Cx *c, Hits *h, Decl *in, int nin)
{
    int cnt = 0;
    for (int i = 0; i < h->n; i++) for (int k = 0; k < h->h[i].n; k++) cnt += is_custom(&h->h[i].d[k]);
    for (int k = 0; k < nin; k++) cnt += is_custom(&in[k]);
    if (!cnt) return;
    Vars *v = aa(c->a, sizeof *v + (size_t)cnt * sizeof v->v[0]);
    v->up = c->s->vars;
    for (int pass = 0; pass < 2; pass++) for (int i = 0; i <= h->n; i++) {
        Decl *d = i < h->n ? h->h[i].d : in;
        int n = i < h->n ? h->h[i].n : nin;
        for (int k = 0; k < n; k++) if (is_custom(&d[k]) && d[k].important == pass) {
            int q = 0;
            while (q < v->n && v->v[q].name != d[k].custom) q++;
            if (q == v->n) v->n++;
            v->v[q].name = d[k].custom; v->v[q].t = d[k].tok; v->v[q].nt = d[k].ntok; v->v[q].done = !d[k].has_var;
        }
    }
    c->s->vars = v;
    const Tok *t; int n;
    for (int q = 0; q < v->n; q++) if (!v->v[q].done) var_find(c, v, v->v[q].name, &t, &n, 0);
}
static int early(int pr) { return pr == P_font_size || pr == P_font || pr == P_color || pr == P_direction; }
static void finish(Cx *c, Node *n, int root)
{
    Style *s = c->s;
    if (s->font_px < 0) s->font_px = 0;
    if (s->font_px > 2000) s->font_px = 2000;
    for (int i = 0; i < 4; i++) {
        if (s->bs[i] == BS_NONE || s->bs[i] == BS_HIDDEN) s->bw[i] = 0;
        if (s->bw[i] > 2000) s->bw[i] = 2000;
        if (s->bc[i] == CURCOL) s->bc[i] = s->color;
        if (s->pad[i].k == L_LEN && s->pad[i].pct == 0 && s->pad[i].v < 0) s->pad[i].v = 0;
    }
    if (s->olc == CURCOL) s->olc = s->color;
    if (s->shc == CURCOL) s->shc = s->color;
    if (s->decor_c == CURCOL) s->decor_c = s->color;
    if (s->bg == CURCOL) s->bg = s->color;
    if (s->ovx == OV_VISIBLE && s->ovy != OV_VISIBLE && s->ovy != OV_CLIP) s->ovx = OV_AUTO;
    if (s->ovy == OV_VISIBLE && s->ovx != OV_VISIBLE && s->ovx != OV_CLIP) s->ovy = OV_AUTO;
    if (s->pos == POS_ABS || s->pos == POS_FIXED) s->flt = 0;
    if (s->flt || s->pos == POS_ABS || s->pos == POS_FIXED || root) switch (s->display) {
        case D_INLINE: case D_INLINE_BLOCK: case D_ROW_GROUP: case D_HEAD_GROUP: case D_FOOT_GROUP: case D_ROW: case D_CELL: case D_CAPTION: case D_COL: case D_COL_GROUP: s->display = D_BLOCK; break;
        case D_INLINE_FLEX: s->display = D_FLEX; break; case D_INLINE_GRID: s->display = D_GRID; break; case D_INLINE_TABLE: s->display = D_TABLE; break; case D_CONTENTS: if (root) s->display = D_BLOCK; break;
    }
    if (n && n->name == N_noscript && !c->p->scripts_on) { if (s->display == D_NONE) s->display = D_INLINE; }
}
static void cascade(Cx *c, Node *n, Hits *h, Decl *in, int nin, int pseudo)
{
    Style *s = c->s;
    sort_hits(h);
    custom_props(c, h, in, nin);
    for (int pass = 0; pass < 2; pass++) {                 /* first what others depend on: the font size and the colour */
        int hinted = pseudo;
        for (int i = 0; i <= h->n; i++) {
            if (!hinted && (i == h->n || h->h[i].key >> 60)) {
                hinted = 1;
                if (pass == 0) hints(c, n);                /* only the attributes; the second pass puts them back where a rule of ours overwrote them */
                else { Style k = *s; hints(c, n); s->font_px = k.font_px; s->color = k.color; s->family = n->name == N_font ? s->family : k.family; }
            }
            if (i < h->n) for (int k = 0; k < h->h[i].n; k++) { Decl *d = &h->h[i].d[k]; if (!d->important && early(d->prop) == !pass) apply(c, d); }
        }
        for (int k = 0; k < nin; k++) if (!in[k].important && early(in[k].prop) == !pass) apply(c, &in[k]);
        for (int i = 0; i < h->n; i++) for (int k = 0; k < h->h[i].n; k++) { Decl *d = &h->h[i].d[k]; if (d->important && early(d->prop) == !pass) apply(c, d); }
        for (int k = 0; k < nin; k++) if (in[k].important && early(in[k].prop) == !pass) apply(c, &in[k]);
    }
}
static int same_bytes(const void *a, const void *b, size_t n) { return a == b || (a && b && !memcmp(a, b, n)); }
/* 0 the same, 1 only painting differs, 2 the layout may change */
static int style_diff(const Style *a, const Style *b)
{
    if (!a || !b) return a != b ? 2 : 0;
    static Style x, y;
    x = *a; y = *b;
    x.vars = y.vars = NULL;
#define PTR(f, sz) do { if (!!x.f != !!y.f || (x.f && !same_bytes(x.f, y.f, sz))) return 2; x.f = y.f = NULL; } while (0)
    PTR(cols, sizeof(Tracks) + (size_t)x.cols->n * sizeof(Track)); PTR(rows, sizeof(Tracks) + (size_t)x.rows->n * sizeof(Track));
    PTR(acols, sizeof(Tracks) + (size_t)x.acols->n * sizeof(Track)); PTR(arows, sizeof(Tracks) + (size_t)x.arows->n * sizeof(Track));
    PTR(areas, sizeof(Areas) + (size_t)x.areas->n * sizeof x.areas->a[0]);
#undef PTR
    if (x.content || y.content) {
        if (!x.content || !y.content || x.content->n != y.content->n) return 2;
        for (int i = 0; i < x.content->n; i++) if (x.content->i[i].k != y.content->i[i].k || x.content->i[i].arg != y.content->i[i].arg || strcmp(x.content->i[i].s ? x.content->i[i].s : "", y.content->i[i].s ? y.content->i[i].s : "")) return 2;
        x.content = y.content = NULL;
    }
    u32 ca = x.color, cb = y.color, da = x.decor_c, db = y.decor_c;
    u8 ka = x.cursor, kb = y.cursor, ea = x.decor, eb = y.decor, va = x.visible, vb = y.visible;
    x.color = y.color; x.decor_c = y.decor_c; x.cursor = y.cursor; x.decor = y.decor; x.visible = y.visible;
    if (memcmp(&x, &y, offsetof(Style, bg))) return 2;
    if (ca != cb || da != db || ka != kb || ea != eb || va != vb || memcmp((char *)&x + offsetof(Style, bg), (char *)&y + offsetof(Style, bg), sizeof x - offsetof(Style, bg))) return 1;
    return 0;
}
static int put_style(Page *p, Style **at, const Style *s)
{
    int d = style_diff(*at, s);
    if (!s) { wf(&p->mem, *at); *at = NULL; return d; }
    if (!*at) *at = wa(&p->mem, sizeof **at);
    **at = *s;                                             /* in place: boxes keep pointing to it */
    return d;
}
void style_all(Page *p)
{
    Arena old = p->sa, *a = &p->sa;
    p->sa.c = NULL; p->sa.total = 0; p->sa.m = &p->mem;
    if (!p->index || p->dirty_rules) index_build(p);
    RuleIndex *x = p->index;
    Style root;
    style_init_root(p, &root);
    Node *top = doc_elem(p);
    Hits h = { 0, 0, 0 }, hb = { 0, 0, 0 }, ha = { 0, 0, 0 };
    int diff = 0;
    p->budget = 60000000;
    for (Node *n = top; n; ) {
        const Style *up = n->parent && n->parent->st && n != top ? n->parent->st : &root;
        if (n->type != ND_ELEM) { n = node_walk(n, top); continue; }
        Style s;
        inherit(p, &s, up);
        if (n->name == N_table && p->quirks && !n->ns) { s.align = AL_START; s.weight = 400; s.italic = 0; s.small_caps = 0; s.line_k = 0; s.wspace = WS_NORMAL; s.font_px = root.font_px; }      /* old pages expect that */
        h.n = hb.n = ha.n = 0;
        if (n->idn && n->idn < x->names) collect(p, n, x->head[0][n->idn], &h, &hb, &ha);
        for (int i = 0; i < n->ncls; i++) {
            int dup = 0;
            for (int k = 0; k < i; k++) dup |= n->cls[k] == n->cls[i];
            if (!dup && n->cls[i] < x->names) collect(p, n, x->head[1][n->cls[i]], &h, &hb, &ha);
        }
        if (n->name < x->names) collect(p, n, x->head[2][n->name], &h, &hb, &ha);
        collect(p, n, x->any, &h, &hb, &ha);
        Cx c = { p, &s, up, n, a, top && top->st && n != top ? top->st->font_px : root.font_px, 0 };
        int nin = 0;
        const char *sa = attr(n, N_style);
        Decl *in = sa && *sa ? css_parse_decls(p, a, sa, (int)strlen(sa), p->base, &nin) : NULL;
        cascade(&c, n, &h, in, nin, 0);
        finish(&c, n, n == top);
        int d = put_style(p, &n->st, &s);
        if (d > diff) diff = d;
        for (int q = 0; q < 2; q++) {                      /* ::before and ::after */
            Hits *k = q ? &ha : &hb;
            Style **at = q ? &n->after : &n->before;
            int have = 0;
            if (k->n && s.display != D_NONE) {
                Style ps;
                inherit(p, &ps, n->st);
                Cx pc = { p, &ps, n->st, n, a, c.rem, 0 };
                cascade(&pc, n, k, NULL, 0, 1);
                finish(&pc, NULL, 0);
                if (ps.content && ps.display != D_NONE) { d = put_style(p, at, &ps); if (d > diff) diff = d; have = 1; }
            }
            if (!have && *at) { put_style(p, at, NULL); diff = 2; }
        }
        if (s.display == D_NONE) {                         /* nothing below is shown: no styles needed */
            for (Node *k = node_walk(n, n); k; k = node_walk(k, n)) if (k->st) { wf(&p->mem, k->st); k->st = NULL; }
            n = node_skip(n, top);
        } else n = node_walk(n, top);
    }
    wf(&p->mem, h.h); wf(&p->mem, hb.h); wf(&p->mem, ha.h);
    arena_free(&old);
    p->need_style = 0;
    if (diff == 2) p->need_layout = 1;
    if (diff) p->need_paint = 1;
}

/* ---- getComputedStyle ------------------------------------------------------------------------------------- */
static void col_text(Buf *b, u32 c) { if (c >> 24 == 255) bfmt(b, "rgb(%u, %u, %u)", c >> 16 & 255, c >> 8 & 255, c & 255); else bfmt(b, "rgba(%u, %u, %u, %.3g)", c >> 16 & 255, c >> 8 & 255, c & 255, (double)(c >> 24) / 255); }
static void px_text(Page *p, Buf *b, float v) { bfmt(b, "%.6gpx", v / p->zoom); }
static void len_text(Page *p, Buf *b, const Len *l, float base) { if (l->k == L_AUTO) bstr(b, "auto"); else if (l->k == L_NONE) bstr(b, "none"); else if (l->k == L_LEN && l->pct && !l->v && base < 0) bfmt(b, "%.6g%%", l->pct); else px_text(p, b, len_px(l, fmax2(0, base))); }
const char *style_get_text(Page *p, Node *n, const char *prop, Buf *b)
{
    static const char *const disp[] = { "none", "inline", "block", "list-item", "inline-block", "flex", "inline-flex", "grid", "inline-grid", "table", "inline-table", "table-row-group", "table-header-group", "table-footer-group", "table-row", "table-cell", "table-caption", "table-column", "table-column-group", "contents", "flow-root" };
    static const char *const posn[] = { "static", "relative", "absolute", "fixed", "sticky" }, *const aln[] = { "start", "left", "right", "center", "justify", "end" }, *const wsn[] = { "normal", "pre", "nowrap", "pre-wrap", "pre-line" }, *const ovn[] = { "visible", "hidden", "scroll", "auto", "clip" };
    static const char *const bsn[] = { "none", "solid", "dashed", "dotted", "double", "groove", "ridge", "inset", "outset", "hidden" };
    const Style *s = n->st;
    Style tmp;
    if (!s) { if (!strcmp(prop, "display")) { bstr(b, "none"); return bdone(b); } style_init_root(p, &tmp); s = &tmp; }
    int pr = css_prop(prop, (int)strlen(prop));
    Box *x = n->box;
    if (pr == P_CUSTOM) {
        Cx c = { p, NULL, NULL, n, &p->sa, 16, 0 };
        const Tok *t; int k;
        if (var_find(&c, s->vars, name_find(&p->names, prop, (int)strlen(prop)), &t, &k, 0)) { Decl d = { 0, 0, 0, k, (Tok *)t, 0 }; css_decl_text(b, &d); }
        return bdone(b);
    }
    switch (pr) {
    case P_display: bstr(b, disp[s->display]); break; case P_position: bstr(b, posn[s->pos]); break; case P_float: bstr(b, s->flt == 1 ? "left" : s->flt ? "right" : "none"); break;
    case P_color: col_text(b, s->color); break; case P_background_color: col_text(b, s->bg); break; case P_opacity: bfmt(b, "%.4g", s->opacity); break; case P_visibility: bstr(b, s->visible ? "visible" : "hidden"); break;
    case P_font_size: px_text(p, b, s->font_px); break; case P_font_weight: bfmt(b, "%d", s->weight); break; case P_font_style: bstr(b, s->italic ? "italic" : "normal"); break; case P_font_family: bstr(b, s->family == WEB_MONO ? "monospace" : s->family == WEB_SERIF ? "serif" : "sans-serif"); break;
    case P_line_height: if (s->line_k == 0) bstr(b, "normal"); else px_text(p, b, s->line_k == 1 ? s->line_h * s->font_px : s->line_h); break;
    case P_width: if (x && x->type != B_INLINE) px_text(p, b, s->border_box ? x->w : x->w - x->p[1] - x->p[3] - x->b[1] - x->b[3]); else len_text(p, b, &s->w, -1); break;
    case P_height: if (x && x->type != B_INLINE) px_text(p, b, s->border_box ? x->h : x->h - x->p[0] - x->p[2] - x->b[0] - x->b[2]); else len_text(p, b, &s->h, -1); break;
    case P_min_width: len_text(p, b, &s->minw, -1); break; case P_max_width: len_text(p, b, &s->maxw, -1); break; case P_min_height: len_text(p, b, &s->minh, -1); break; case P_max_height: len_text(p, b, &s->maxh, -1); break;
    case P_margin_top: case P_margin_right: case P_margin_bottom: case P_margin_left: if (x) px_text(p, b, x->m[pr - P_margin_top]); else len_text(p, b, &s->mar[pr - P_margin_top], -1); break;
    case P_padding_top: case P_padding_right: case P_padding_bottom: case P_padding_left: if (x) px_text(p, b, x->p[pr - P_padding_top]); else len_text(p, b, &s->pad[pr - P_padding_top], -1); break;
    case P_margin: for (int i = 0; i < 4; i++) { if (i) bch(b, ' '); if (x) px_text(p, b, x->m[i]); else len_text(p, b, &s->mar[i], -1); } break;
    case P_padding: for (int i = 0; i < 4; i++) { if (i) bch(b, ' '); if (x) px_text(p, b, x->p[i]); else len_text(p, b, &s->pad[i], -1); } break;
    case P_top: case P_right: case P_bottom: case P_left: len_text(p, b, &s->inset[pr - P_top], -1); break;
    case P_border_top_width: case P_border_right_width: case P_border_bottom_width: case P_border_left_width: px_text(p, b, s->bw[pr - P_border_top_width]); break;
    case P_border_top_style: case P_border_right_style: case P_border_bottom_style: case P_border_left_style: bstr(b, bsn[s->bs[pr - P_border_top_style]]); break;
    case P_border_top_color: case P_border_right_color: case P_border_bottom_color: case P_border_left_color: col_text(b, s->bc[pr - P_border_top_color]); break;
    case P_border_tl: case P_border_tr: case P_border_br: case P_border_bl: len_text(p, b, &s->radius[pr - P_border_tl], -1); break;
    case P_text_align: bstr(b, aln[s->align & 7]); break; case P_white_space: bstr(b, wsn[s->wspace]); break; case P_direction: bstr(b, s->rtl ? "rtl" : "ltr"); break;
    case P_overflow: case P_overflow_x: bstr(b, ovn[s->ovx]); break; case P_overflow_y: bstr(b, ovn[s->ovy]); break; case P_z_index: if (s->has_z) bfmt(b, "%d", s->z); else bstr(b, "auto"); break;
    case P_box_sizing: bstr(b, s->border_box ? "border-box" : "content-box"); break; case P_flex_direction: { static const char *const f[] = { "row", "row-reverse", "column", "column-reverse" }; bstr(b, f[s->fdir & 3]); break; }
    case P_flex_grow: bfmt(b, "%g", s->grow); break; case P_flex_shrink: bfmt(b, "%g", s->shrink); break; case P_order: bfmt(b, "%d", s->order); break; case P_transform: bstr(b, "none"); break; case P_cursor: bstr(b, s->cursor == 1 + WEB_CUR_HAND ? "pointer" : "auto"); break;
    case P_text_decoration_line: case P_text_decoration: bstr(b, s->decor & 1 ? "underline" : s->decor & 4 ? "line-through" : "none"); break; case P_letter_spacing: if (s->letter) px_text(p, b, s->letter); else bstr(b, "normal"); break;
    case P_text_transform: bstr(b, s->transform == 1 ? "uppercase" : s->transform == 2 ? "lowercase" : s->transform == 3 ? "capitalize" : "none"); break; case P_background_image: if (s->bgimg) { bstr(b, "url(\""); bstr(b, s->bgimg->url); bstr(b, "\")"); } else bstr(b, "none"); break;
    }
    return bdone(b);
}
