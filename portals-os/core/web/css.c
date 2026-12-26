/*
 * css.c - style sheets: the tokenizer, rules, selectors, media queries,
 * colour names. Declarations are kept as tokens; style.c gives them meaning.
 */
#include "css.h"
#include "colors.h"

const char *const css_kw_names[] = { "",
#define K(n) #n,
#define K2(n, s) s,
#include "csskw.h"
#undef K
#undef K2
};
static const char *const prop_names[] = { "",
#define P(i, n, inh, a, b) n,
#include "props.h"
#undef P
    "--" };
/* one static hash table for each list; filled on the first use */
static short kw_hash[1024], prop_hash[1024];
static void fill(short *h, const char *const *names, int n)
{
    for (int i = 1; i < n; i++) { u32 k = hash_bytes(names[i], (int)strlen(names[i])) & 1023; while (h[k]) k = (k + 1) & 1023; h[k] = (short)i; }
}
static int look(short *h, const char *const *names, const char *s, int n)
{
    char t[48];
    if (n <= 0 || n > 47) return 0;
    for (int i = 0; i < n; i++) t[i] = (char)lower((u8)s[i]);
    t[n] = 0;
    for (u32 k = hash_bytes(t, n) & 1023; h[k]; k = (k + 1) & 1023) if (!strcmp(names[h[k]], t)) return h[k];
    return 0;
}
static void init(void) { static int done; if (!done) { fill(kw_hash, css_kw_names, K_COUNT); fill(prop_hash, prop_names, P_CUSTOM); done = 1; } }
int css_kw(const char *s, int n) { init(); return look(kw_hash, css_kw_names, s, n); }
int css_prop(const char *s, int n) { init(); if (n > 2 && s[0] == '-' && s[1] == '-') return P_CUSTOM; int p = look(prop_hash, prop_names, s, n); if (!p && n > 8 && ieqn(s, "-webkit-", 8)) p = look(prop_hash, prop_names, s + 8, n - 8); return p; }
const char *css_prop_name(int p) { return p > 0 && p < P_COUNT ? prop_names[p] : ""; }

/* ---- colours ------------------------------------------------------------------------ */
static int hexv(int c) { c = lower(c); return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static int hex_color(const char *s, int n, u32 *out)
{
    u32 v[8];
    if (n != 3 && n != 4 && n != 6 && n != 8) return 0;
    for (int i = 0; i < n; i++) { int h = hexv((u8)s[i]); if (h < 0) return 0; v[i] = (u32)h; }
    if (n <= 4) *out = (u32)(n == 4 ? v[3] * 17 : 255) << 24 | v[0] * 17 << 16 | v[1] * 17 << 8 | v[2] * 17;
    else *out = (u32)(n == 8 ? v[6] << 4 | v[7] : 255) << 24 | v[0] << 20 | v[1] << 16 | v[2] << 12 | v[3] << 8 | v[4] << 4 | v[5];
    return 1;
}
static int name_color(const char *s, int n, u32 *out)
{
    int lo = 0, hi = COUNT(colour) - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2, c = 0, i = 0;
        while (i < n && (c = lower((u8)s[i]) - (u8)colour[m].n[i]) == 0) i++;
        if (!c && colour[m].n[n]) c = -1;
        if (!c) { *out = 0xFF000000u | colour[m].c; return 1; }
        if (c < 0) hi = m - 1; else lo = m + 1;
    }
    return 0;
}
int css_color(const char *s, u32 *out)            /* names and hex (also without '#', as in <font color>) */
{
    while (is_ws((u8)*s)) s++;
    int n = (int)strlen(s);
    while (n && is_ws((u8)s[n - 1])) n--;
    if (*s == '#') return hex_color(s + 1, n - 1, out);
    return name_color(s, n, out) || (n == 6 && hex_color(s, n, out));
}

/* ---- the tokenizer ---------------------------------------------------------------------- */
static int id_start(int c) { return (c | 32) >= 'a' && (c | 32) <= 'z' ? 1 : c == '_' || c >= 0x80 || c == '\\'; }
static int id_char(int c) { return id_start(c) || (c >= '0' && c <= '9') || c == '-'; }
static int starts_ident(const char *s, int n) { return n > 0 && (id_start((u8)s[0]) || (s[0] == '-' && n > 1 && (id_start((u8)s[1]) || s[1] == '-'))); }
/* an identifier or the inside of a string, escapes resolved */
static const char *unesc(Arena *a, const char *s, int n, int *out)
{
    if (!memchr(s, '\\', (size_t)n)) { *out = n; return astr(a, s, n); }
    char *o = aa(a, (size_t)n * 3 + 4);
    int k = 0;
    for (int i = 0; i < n; ) {
        if (s[i] != '\\' || i + 1 >= n) { o[k++] = s[i++]; continue; }
        i++;
        if (hexv((u8)s[i]) >= 0) {
            u32 v = 0;
            int d = 0;
            while (i < n && d < 6 && hexv((u8)s[i]) >= 0) { v = v * 16 + (u32)hexv((u8)s[i++]); d++; }
            if (i < n && is_ws((u8)s[i])) i++;
            k += utf8_put(o + k, v ? v : 0xFFFD);
        } else if (s[i] == '\n') i++;
        else o[k++] = s[i++];
    }
    o[k] = 0; *out = k;
    return o;
}
static int ident_end(const char *s, int i, int n) { while (i < n && id_char((u8)s[i])) i += s[i] == '\\' && i + 1 < n ? 2 : 1; return i < n ? i : n; }
typedef struct { Tok *t; int n, cap; } TokV;
static Tok *tadd(Arena *a, TokV *v)
{
    if (v->n >= v->cap) { int c = v->cap ? v->cap * 2 : 16; Tok *t = aa(a, (size_t)c * sizeof *t); if (v->n) memcpy(t, v->t, (size_t)v->n * sizeof *t); v->t = t; v->cap = c; }
    Tok *t = &v->t[v->n++];
    memset(t, 0, sizeof *t);
    return t;
}
static const char *const unit_names[] = { "", "px", "em", "rem", "ex", "ch", "vw", "vh", "vmin", "vmax", "pt", "pc", "in", "cm", "mm", "q", "deg", "rad", "grad", "turn", "s", "ms", "fr", "lh", "dpi", "dpcm", "dppx" };
Tok *css_tokens(Arena *a, const char *s, int n, int *count, const char *base)
{
    TokV v = { 0, 0, 0 };
    int i = 0, ws = 0;
    init();
    while (i < n) {
        int c = (u8)s[i];
        if (is_ws(c)) { ws = 1; i++; continue; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') { i += 2; while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++; i += 2; continue; }
        if (c == '<' && n - i >= 4 && !memcmp(s + i, "<!--", 4)) { i += 4; continue; }
        if (c == '-' && n - i >= 3 && !memcmp(s + i, "-->", 3)) { i += 3; continue; }
        Tok *t = tadd(a, &v);
        t->ws = (u8)ws; ws = 0;
        int sign = c == '+' || c == '-';
        int d = i + sign;
        if (d < n && ((s[d] >= '0' && s[d] <= '9') || (s[d] == '.' && d + 1 < n && s[d + 1] >= '0' && s[d + 1] <= '9'))) {
            char num[64];
            int k = 0, e = i;
            if (sign) num[k++] = s[e++];
            while (e < n && s[e] >= '0' && s[e] <= '9') { if (k < 60) num[k++] = s[e]; e++; }
            if (e + 1 < n && s[e] == '.' && s[e + 1] >= '0' && s[e + 1] <= '9') { if (k < 60) num[k++] = '.'; e++; while (e < n && s[e] >= '0' && s[e] <= '9') { if (k < 60) num[k++] = s[e]; e++; } }
            if (e + 1 < n && (s[e] | 32) == 'e' && ((s[e + 1] >= '0' && s[e + 1] <= '9') || (e + 2 < n && (s[e + 1] == '-' || s[e + 1] == '+') && s[e + 2] >= '0' && s[e + 2] <= '9'))) { int q = e + 1; if (k < 55) { num[k++] = 'e'; num[k++] = s[q]; } q++; while (q < n && s[q] >= '0' && s[q] <= '9') { if (k < 60) num[k++] = s[q]; q++; } e = q; }
            num[k] = 0;
            double val = parse_double(num, NULL);
            t->v = (float)(val > 1e7 ? 1e7 : val < -1e7 ? -1e7 : val);
            t->t = TK_NUM;
            if (e < n && s[e] == '%') { t->t = TK_PCT; e++; }
            else if (starts_ident(s + e, n - e)) {
                int u = e;
                e = ident_end(s, e, n);
                t->t = TK_DIM;
                t->s = astr(a, s + i, e - i); t->n = e - i;       /* also "2n+1" of :nth-child */
                int ul = e - u;
                const char *un = s + u;
                if (ul > 2 && (un[0] | 32) != 'v' && un[1] == 'v') { un++; ul--; }      /* svh, dvh, lvh = vh */
                for (int q = 1; q < COUNT(unit_names); q++) if ((int)strlen(unit_names[q]) == ul && ieqn(unit_names[q], un, ul)) t->unit = (u8)q;
            }
            i = e;
            continue;
        }
        if (starts_ident(s + i, n - i)) {
            int e = ident_end(s, i, n);
            if (e == i) e = i + 1;
            t->s = unesc(a, s + i, e - i, &t->n);
            t->t = TK_IDENT; t->kw = look(kw_hash, css_kw_names, t->s, t->n);
            if (e < n && s[e] == '(') {
                e++;
                t->t = TK_FUNC;
                if (t->n == 3 && ieq(t->s, "url")) {
                    int q = e;
                    while (q < n && is_ws((u8)s[q])) q++;
                    int b, f;
                    if (q < n && (s[q] == '"' || s[q] == '\'')) { char qc = s[q++]; b = q; while (q < n && s[q] != qc) q += s[q] == '\\' ? 2 : 1; f = imin(q, n); q++; while (q < n && s[q] != ')') q++; }
                    else { b = q; while (q < n && s[q] != ')') q += s[q] == '\\' ? 2 : 1; f = imin(q, n); while (f > b && is_ws((u8)s[f - 1])) f--; }
                    t->t = TK_URL;
                    t->s = unesc(a, s + b, imax(0, f - b), &t->n);
                    if (base) {
                        int need = WEB_URL_MAX;
                        if (t->n > 1000) { need = t->n + WEB_URL_MAX; }
                        char *u = malloc((size_t)need * 3);
                        if (u) { if (web_url_join(base, t->s, u, need * 3 > (1 << 24) ? 1 << 24 : need * 3)) { t->n = (int)strlen(u); t->s = astr(a, u, t->n); } free(u); }
                    }
                    e = imin(n, q + 1);
                }
            } else if (name_color(t->s, t->n, &t->col)) t->iscol = 1;
            i = e;
            continue;
        }
        if (c == '"' || c == '\'') {
            int e = i + 1;
            while (e < n && s[e] != c && s[e] != '\n') e += s[e] == '\\' ? 2 : 1;
            e = imin(e, n);
            t->t = TK_STR; t->s = unesc(a, s + i + 1, e - i - 1, &t->n);
            i = e < n ? e + 1 : n;
            continue;
        }
        if (c == '#' && i + 1 < n && id_char((u8)s[i + 1])) {
            int e = ident_end(s, i + 1, n);
            t->t = TK_HASH; t->s = unesc(a, s + i + 1, e - i - 1, &t->n);
            t->iscol = (u8)hex_color(t->s, t->n, &t->col);
            i = e;
            continue;
        }
        if (c == '@' && starts_ident(s + i + 1, n - i - 1)) { int e = ident_end(s, i + 1, n); t->t = TK_AT; t->s = unesc(a, s + i + 1, e - i - 1, &t->n); i = e; continue; }
        t->ch = (char)c;
        t->t = c == ':' ? TK_COLON : c == ';' ? TK_SEMI : c == ',' ? TK_COMMA : c == '[' ? TK_LB : c == ']' ? TK_RB : c == '(' ? TK_LP : c == ')' ? TK_RP : c == '{' ? TK_LC : c == '}' ? TK_RC : TK_DELIM;
        i++;
    }
    Tok *e = tadd(a, &v);
    e->ws = 1;
    *count = v.n - 1;
    return v.t;
}
static void tok_text(Buf *b, const Tok *t)
{
    if (t->ws && b->n) bch(b, ' ');
    switch (t->t) {
    case TK_IDENT: bput(b, t->s, t->n); break;
    case TK_FUNC: bput(b, t->s, t->n); bch(b, '('); break;
    case TK_AT: bch(b, '@'); bput(b, t->s, t->n); break;
    case TK_HASH: bch(b, '#'); bput(b, t->s, t->n); break;
    case TK_STR: bch(b, '"'); bput(b, t->s, t->n); bch(b, '"'); break;
    case TK_URL: bstr(b, "url(\""); bput(b, t->s, t->n); bstr(b, "\")"); break;
    case TK_NUM: bfmt(b, "%.6g", t->v); break;
    case TK_PCT: bfmt(b, "%.6g%%", t->v); break;
    case TK_DIM: if (t->unit) bfmt(b, "%.6g%s", t->v, unit_names[t->unit]); else bput(b, t->s, t->n); break;
    case TK_END: break;
    default: bch(b, t->ch);
    }
}
void css_decl_text(Buf *b, const Decl *d) { Buf t = { b->m, NULL, 0, 0 }; for (int i = 0; i < d->ntok; i++) tok_text(&t, &d->tok[i]); bstr(b, bdone(&t)); wf(b->m, t.p); }

/* ---- selectors ------------------------------------------------------------------------------- */
typedef struct { Page *p; Arena *a; Tok *t; int i, n, depth; } Ps;
static int closing(Ps *s, int from) { int d = 0; for (int i = from; i < s->n; i++) { int t = s->t[i].t; if (t == TK_LP || t == TK_FUNC || t == TK_LB) d++; else if (t == TK_RP || t == TK_RB) { if (!d) return i; d--; } } return s->n; }
static Sel *sel_list(Ps *s, int end, int rel);
static int parse_nth(Ps *s, int end, int *A, int *B)
{
    char b[64];
    int k = 0, r = 0;
    for (; s->i < end && k < 40; s->i++) {
        Tok *t = &s->t[s->i];
        if (t->t == TK_IDENT && t->kw == 0 && ieq(t->s, "of")) break;
        if (t->t == TK_NUM) k += snprintf(b + k, 20, t->v >= 0 && k ? "+%d" : "%d", (int)t->v);
        else if ((t->t == TK_DIM || t->t == TK_IDENT) && t->n < 16) k += snprintf(b + k, 20, "%s", t->s);
        else if (t->t == TK_DELIM && (t->ch == '+' || t->ch == '-')) { if (s->i + 1 < end && s->t[s->i + 1].t == TK_NUM && t->ch == '+') continue; b[k++] = t->ch; }
        else return 0;
    }
    b[k] = 0;
    if (ieq(b, "odd")) { *A = 2; *B = 1; return 1; }
    if (ieq(b, "even")) { *A = 2; *B = 0; return 1; }
    const char *q = b;
    int neg = 0, v = 0, any = 0;
    if (*q == '+' || *q == '-') neg = *q++ == '-';
    while (*q >= '0' && *q <= '9') { if (v < 1000000) v = v * 10 + *q - '0'; q++; any = 1; }
    if ((*q | 32) == 'n') {
        *A = (any ? v : 1) * (neg ? -1 : 1);
        q++;
        neg = 0; v = 0; r = 1;
        while (*q == '+' || *q == '-') { if (*q == '-') neg = 1; q++; }
        while (*q >= '0' && *q <= '9') { if (v < 1000000) v = v * 10 + *q - '0'; q++; }
        *B = neg ? -v : v;
    } else if (any) { *A = 0; *B = neg ? -v : v; r = 1; }
    return r && !*q;
}
static int simple_add(Ps *s, Simple *buf, int *n, Sel *sel)
{
    static const struct { const char *n; u8 k; } pc[] = {
        { "root", S_ROOT }, { "first-child", S_FIRST }, { "last-child", S_LAST }, { "only-child", S_ONLY }, { "empty", S_EMPTY }, { "first-of-type", S_FIRSTTYPE }, { "last-of-type", S_LASTTYPE }, { "only-of-type", S_ONLYTYPE },
        { "link", S_LINK }, { "any-link", S_LINK }, { "-webkit-any-link", S_LINK }, { "visited", S_NEVER }, { "hover", S_HOVER }, { "active", S_ACTIVE }, { "focus", S_FOCUS }, { "focus-visible", S_FOCUS }, { "focus-within", S_FOCUSWITHIN },
        { "checked", S_CHECKED }, { "disabled", S_DISABLED }, { "enabled", S_ENABLED }, { "target", S_TARGET }, { "placeholder-shown", S_PLACEHOLDER }, { "scope", S_SCOPE }, { "required", S_REQUIRED }, { "optional", S_OPTIONAL },
        { "read-only", S_READONLY }, { "read-write", S_READWRITE }, { "defined", S_ALWAYS }, { "valid", S_ALWAYS }, { "invalid", S_NEVER }, { "fullscreen", S_NEVER }, { "autofill", S_NEVER }, { "-webkit-autofill", S_NEVER },
        { "indeterminate", S_NEVER }, { "default", S_NEVER }, { "modal", S_NEVER }, { "popover-open", S_NEVER }, { "in-range", S_ALWAYS }, { "out-of-range", S_NEVER }, { "user-invalid", S_NEVER }, { "user-valid", S_NEVER } };
    static const struct { const char *n; u8 k; } pf[] = { { "not", S_NOT }, { "is", S_IS }, { "matches", S_IS }, { "-webkit-any", S_IS }, { "where", S_WHERE }, { "has", S_HAS }, { "nth-child", S_NTH }, { "nth-last-child", S_NTHLAST }, { "nth-of-type", S_NTHTYPE }, { "nth-last-of-type", S_NTHLASTTYPE }, { "lang", S_LANG } };
    Tok *t = &s->t[s->i];
    Simple *x = &buf[*n];
    memset(x, 0, sizeof *x);
    if (*n >= 30) return 0;
    if (t->t == TK_IDENT) {
        char low[128];
        if (t->n > 127) return 0;
        for (int i = 0; i <= t->n; i++) low[i] = (char)lower((u8)t->s[i]);
        x->k = S_TAG; x->name = name_of(&s->p->names, low, t->n); sel->spec += 1; s->i++; (*n)++; return 1;
    }
    if (t->t == TK_DELIM && t->ch == '*') { x->k = S_ANY; s->i++; (*n)++; return 1; }
    if (t->t == TK_HASH) { x->k = S_ID; x->name = name_of(&s->p->names, t->s, t->n); sel->spec += 0x10000; s->i++; (*n)++; return 1; }
    if (t->t == TK_DELIM && t->ch == '.') {
        Tok *c = t + 1;
        if (s->i + 1 >= s->n || c->t != TK_IDENT || c->ws) return 0;
        x->k = S_CLASS; x->name = name_of(&s->p->names, c->s, c->n); sel->spec += 0x100; s->i += 2; (*n)++; return 1;
    }
    if (t->t == TK_LB) {
        int e = closing(s, s->i + 1), i = s->i + 1;
        if (e >= s->n || i >= e) return 0;
        if (s->t[i].t == TK_DELIM && (s->t[i].ch == '*' || s->t[i].ch == '|')) i += s->t[i].ch == '*' ? 2 : 1;
        if (i >= e || s->t[i].t != TK_IDENT) return 0;
        char low[128];
        if (s->t[i].n > 127) return 0;
        for (int k = 0; k <= s->t[i].n; k++) low[k] = (char)lower((u8)s->t[i].s[k]);
        x->k = S_ATTR; x->name = name_of(&s->p->names, low, s->t[i].n);
        i++;
        if (i < e) {
            if (s->t[i].t != TK_DELIM) return 0;
            x->op = (u8)s->t[i].ch;
            if (x->op != '=') { i++; if (i >= e || s->t[i].t != TK_DELIM || s->t[i].ch != '=' || !strchr("~|^$*", x->op)) return 0; }
            i++;
            if (i >= e || (s->t[i].t != TK_IDENT && s->t[i].t != TK_STR && s->t[i].t != TK_NUM && s->t[i].t != TK_DIM)) return 0;
            if (s->t[i].t == TK_NUM) { char nb[32]; snprintf(nb, sizeof nb, "%g", s->t[i].v); x->val = astr(s->a, nb, (int)strlen(nb)); } else x->val = s->t[i].s;
            i++;
            if (i < e && s->t[i].t == TK_IDENT) { x->ci = (s->t[i].s[0] | 32) == 'i'; i++; }
            if (i != e) return 0;
            if (x->name == N_type) x->ci = 1;
        }
        sel->spec += 0x100; s->i = e + 1; (*n)++;
        return 1;
    }
    if (t->t == TK_COLON) {
        int dbl = s->i + 1 < s->n && t[1].t == TK_COLON && !t[1].ws;
        Tok *c = t + 1 + dbl;
        if (s->i + 1 + dbl >= s->n || c->ws) return 0;
        if (c->t == TK_IDENT && (dbl || ieq(c->s, "before") || ieq(c->s, "after") || ieq(c->s, "first-line") || ieq(c->s, "first-letter"))) {
            sel->pseudo = ieq(c->s, "before") ? 1 : ieq(c->s, "after") ? 2 : 3;
            sel->spec += 1; s->i += 2 + dbl;
            return 1;
        }
        if (dbl) { if (c->t == TK_FUNC) { sel->pseudo = 3; s->i = closing(s, s->i + 3) + 1; return 1; } return 0; }
        if (c->t == TK_IDENT) {
            for (int i = 0; i < COUNT(pc); i++) if (ieq(pc[i].n, c->s)) {
                x->k = pc[i].k; sel->spec += 0x100; s->i += 2; (*n)++;
                if (x->k == S_HOVER) s->p->has_hover_rules = 1;
                if (x->k == S_ACTIVE) s->p->has_active_rules = 1;
                if (x->k == S_FOCUS || x->k == S_FOCUSWITHIN) s->p->has_focus_rules = 1;
                return 1;
            }
            return 0;
        }
        if (c->t == TK_FUNC) {
            int e = closing(s, s->i + 2);
            if (e >= s->n) return 0;
            for (int i = 0; i < COUNT(pf); i++) if (ieq(pf[i].n, c->s)) {
                x->k = pf[i].k;
                s->i += 2;
                if (x->k == S_LANG) { x->val = s->t[s->i].s ? s->t[s->i].s : ""; sel->spec += 0x100; }
                else if (x->k >= S_NTH && x->k <= S_NTHLASTTYPE) { if (!parse_nth(s, e, &x->a, &x->b)) return 0; if (s->i < e) { s->i++; x->sub = sel_list(s, e, 0); if (!x->sub) return 0; } sel->spec += 0x100; }
                else {
                    if (++s->depth > 8) return 0;
                    if (s->i >= e) { if (x->k == S_NOT || x->k == S_HAS) return 0; x->k = S_NEVER; }
                    else {
                        x->sub = sel_list(s, e, x->k == S_HAS);
                        if (!x->sub) return 0;
                        u32 mx = 0;
                        for (Sel *q = x->sub; q; q = q->next) if (q->spec > mx) mx = q->spec;
                        if (x->k != S_WHERE) sel->spec += mx;
                    }
                    s->depth--;
                }
                s->i = e + 1; (*n)++;
                return 1;
            }
        }
    }
    return 0;
}
static Sel *sel_one(Ps *s, int end, int rel)
{
    Sel *sel = aa(s->a, sizeof *sel);
    Comp *left = NULL;
    int comb = 0, comps = 0;
    if (rel && s->i < end && s->t[s->i].t == TK_DELIM && strchr(">+~", s->t[s->i].ch)) sel->rel = (u8)s->t[s->i++].ch;
    else if (rel) sel->rel = ' ';
    for (;;) {
        Simple buf[32];
        int n = 0, start = s->i;
        if (s->i >= end || s->t[s->i].t == TK_COMMA) return NULL;
        while (s->i < end && s->t[s->i].t != TK_COMMA && (s->i == start || !s->t[s->i].ws) && !(s->t[s->i].t == TK_DELIM && strchr(">+~", s->t[s->i].ch))) if (!simple_add(s, buf, &n, sel)) return NULL;
        if (s->i == start || ++comps > 40) return NULL;
        Comp *c = aa(s->a, sizeof *c);
        c->left = left; c->comb = (u8)comb; c->n = n;
        c->s = aa(s->a, (size_t)(n ? n : 1) * sizeof(Simple));
        memcpy(c->s, buf, (size_t)n * sizeof(Simple));
        left = c;
        if (s->i >= end || s->t[s->i].t == TK_COMMA) { sel->right = c; return sel; }
        comb = ' ';
        if (s->t[s->i].t == TK_DELIM && strchr(">+~", s->t[s->i].ch)) comb = s->t[s->i++].ch;
        if (sel->pseudo) return NULL;
    }
}
static Sel *sel_list(Ps *s, int end, int rel)
{
    Sel *first = NULL, **at = &first;
    for (int k = 0; k < 2000; k++) {
        Sel *one = sel_one(s, end, rel);
        if (!one) return NULL;
        *at = one; at = &one->next;
        if (s->i >= end) return first;
        s->i++;                                            /* the comma */
    }
    return NULL;
}
Sel *css_parse_selectors(Page *p, Arena *a, const char *str, int n)
{
    Ps s = { p, a, NULL, 0, 0, 0 };
    s.t = css_tokens(a, str, n, &s.n, NULL);
    return s.n ? sel_list(&s, s.n, 0) : NULL;
}

/* ---- matching ----------------------------------------------------------------------------------- */
int is_link(Node *n) { return n->type == ND_ELEM && (n->name == N_a || n->name == N_area) && attr(n, N_href); }
static Node *prev_el(Node *n) { do n = n->prev; while (n && n->type != ND_ELEM); return n; }
static Node *next_el(Node *n) { do n = n->next; while (n && n->type != ND_ELEM); return n; }
static int nth(int idx, int a, int b) { idx -= b; return a == 0 ? idx == 0 : idx % a == 0 && idx / a >= 0; }
static int feq(const char *a, const char *b, int n, int ci) { return ci ? ieqn(a, b, n) : !strncmp(a, b, (size_t)n); }
static int attr_ok(const Simple *x, const char *v)
{
    if (!x->op) return 1;
    int vn = (int)strlen(v), n = (int)strlen(x->val);
    switch (x->op) {
    case '=': return vn == n && feq(v, x->val, n, x->ci);
    case '^': return n && vn >= n && feq(v, x->val, n, x->ci);
    case '$': return n && vn >= n && feq(v + vn - n, x->val, n, x->ci);
    case '*': if (n) for (int i = 0; i + n <= vn; i++) if (feq(v + i, x->val, n, x->ci)) return 1; return 0;
    case '|': return vn >= n && feq(v, x->val, n, x->ci) && (vn == n || v[n] == '-');
    case '~': if (n) for (int i = 0; i + n <= vn; i++) if ((!i || is_ws((u8)v[i - 1])) && (i + n == vn || is_ws((u8)v[i + n])) && feq(v + i, x->val, n, x->ci)) return 1; return 0;
    }
    return 0;
}
static int simple_ok(Page *p, const Simple *x, Node *n, Node *scope)
{
    int k = 1;
    switch (x->k) {
    case S_TAG: return n->name == x->name;
    case S_ANY: case S_ALWAYS: return 1;
    case S_NEVER: return 0;
    case S_ID: return n->idn == x->name;
    case S_CLASS: for (int i = 0; i < n->ncls; i++) if (n->cls[i] == x->name) return 1; return 0;
    case S_ATTR: { const char *v = attr(n, x->name); return v && attr_ok(x, v); }
    case S_NOT: return !sel_match_any(p, x->sub, n, scope);
    case S_IS: case S_WHERE: return sel_match_any(p, x->sub, n, scope);
    case S_HAS:
        for (Sel *s = x->sub; s; s = s->next) {
            Node *c = s->rel == '+' || s->rel == '~' ? next_el(n) : n->first;
            for (; c; c = s->rel == '~' ? next_el(c) : s->rel == '+' ? NULL : s->rel == '>' ? c->next : node_walk(c, n)) { if (--p->budget < 0) return 0; if (c->type == ND_ELEM && comp_match(p, s->right, c, n)) return 1; }
        }
        return 0;
    case S_ROOT: return n->parent && n->parent->type == ND_DOC;
    case S_SCOPE: return scope ? n == scope : n->parent && n->parent->type == ND_DOC;
    case S_FIRST: return !prev_el(n);
    case S_LAST: return !next_el(n);
    case S_ONLY: return !prev_el(n) && !next_el(n);
    case S_EMPTY: for (Node *c = n->first; c; c = c->next) if (c->type == ND_ELEM || (c->type == ND_TEXT && c->len)) return 0; return 1;
    case S_NTH: case S_NTHLAST: if (x->sub && !sel_match_any(p, x->sub, n, scope)) return 0; for (Node *s = n; (s = x->k == S_NTH ? prev_el(s) : next_el(s)); ) if (!x->sub || sel_match_any(p, x->sub, s, scope)) k++; p->budget -= k; return nth(k, x->a, x->b);
    case S_NTHTYPE: for (Node *s = n; (s = prev_el(s)); ) k += s->name == n->name; p->budget -= k; return nth(k, x->a, x->b);
    case S_NTHLASTTYPE: for (Node *s = n; (s = next_el(s)); ) k += s->name == n->name; p->budget -= k; return nth(k, x->a, x->b);
    case S_FIRSTTYPE: case S_ONLYTYPE: case S_LASTTYPE:
        if (x->k != S_LASTTYPE) for (Node *s = n; (s = prev_el(s)); ) if (s->name == n->name) return 0;
        if (x->k != S_FIRSTTYPE) for (Node *s = n; (s = next_el(s)); ) if (s->name == n->name) return 0;
        return 1;
    case S_LINK: return is_link(n);
    case S_HOVER: return n->hoverf;
    case S_ACTIVE: return n->activef;
    case S_FOCUS: return p->focus == n;
    case S_FOCUSWITHIN: return p->focus && node_in(p->focus, n);
    case S_CHECKED: return n->checked;
    case S_DISABLED: return is_disabled(n);
    case S_ENABLED: return (n->name == N_input || n->name == N_button || n->name == N_select || n->name == N_textarea) && !is_disabled(n);
    case S_TARGET: { const char *h = strchr(p->url, '#'); return h && h[1] && n->idn && !strcmp(name_str(&p->names, n->idn), h + 1); }
    case S_PLACEHOLDER: return is_text_field(n) && !*field_value(n);
    case S_REQUIRED: return attr(n, N_required) != NULL;
    case S_OPTIONAL: return (n->name == N_input || n->name == N_select || n->name == N_textarea) && !attr(n, N_required);
    case S_READONLY: return !is_text_field(n) || attr(n, N_readonly);
    case S_READWRITE: return is_text_field(n) && !attr(n, N_readonly);
    case S_LANG: for (Node *a = n; a; a = a->parent) { const char *l = attr(a, N_lang); if (l) { int m = (int)strlen(x->val); return ieqn(l, x->val, m) && (!l[m] || l[m] == '-'); } } return 0;
    }
    return 0;
}
int comp_match(Page *p, Comp *c, Node *n, Node *scope)
{
    if (--p->budget < 0) return 0;
    for (int i = 0; i < c->n; i++) if (!simple_ok(p, &c->s[i], n, scope)) return 0;
    if (!c->left) return 1;
    Node *m = n;
    switch (c->comb) {
    case '>': m = n->parent; return m && m->type == ND_ELEM && comp_match(p, c->left, m, scope);
    case '+': m = prev_el(n); return m && comp_match(p, c->left, m, scope);
    case '~': while ((m = prev_el(m))) if (comp_match(p, c->left, m, scope)) return 1; return 0;
    default: while ((m = m->parent) && m->type == ND_ELEM) if (comp_match(p, c->left, m, scope)) return 1; return 0;
    }
}
int sel_match_any(Page *p, Sel *l, Node *n, Node *scope)
{
    if (n->type != ND_ELEM) return 0;
    for (; l; l = l->next) if (!l->pseudo && comp_match(p, l->right, n, scope)) return 1;
    return 0;
}

/* ---- media queries -------------------------------------------------------------------------------- */
static float mq_px(const Tok *t) { switch (t->unit) { case UN_EM: case UN_REM: return t->v * 16; case UN_PT: return t->v * 4 / 3; case UN_CM: return t->v * 37.8f; case UN_IN: return t->v * 96; } return t->v; }
static int mq_cmp(float a, int op, float b) { return op == '<' ? a < b : op == '>' ? a > b : op == 'l' ? a <= b + 0.001f : op == 'g' ? a >= b - 0.001f : fabsf(a - b) < 0.01f; }
static int mq_op(const Tok *t, int *i, int n)
{
    if (*i >= n || t[*i].t != TK_DELIM || !strchr("<>=", t[*i].ch)) return 0;
    int c = t[(*i)++].ch;
    if (c != '=' && *i < n && t[*i].t == TK_DELIM && t[*i].ch == '=') { (*i)++; return c == '<' ? 'l' : 'g'; }
    return c;
}
static float mq_value(Page *p, const char *nm, int *ok)
{
    float w = (float)(p->vw / p->zoom), h = (float)(p->vh / p->zoom);
    *ok = 1;
    if (ieq(nm, "width") || ieq(nm, "device-width")) return w;
    if (ieq(nm, "height") || ieq(nm, "device-height")) return h;
    if (ieq(nm, "aspect-ratio")) return h > 0 ? w / h : 1;
    if (ieq(nm, "resolution")) return 1;
    *ok = 0;
    return 0;
}
/* one feature: tokens between the parentheses */
static int mq_feature(Page *p, const Tok *t, int n)
{
    int ok;
    if (n <= 0) return 0;
    if (t[0].t == TK_IDENT && (n == 1 || t[1].t == TK_COLON)) {
        const char *nm = t[0].s;
        int kw = n > 2 && t[2].t == TK_IDENT ? t[2].kw : 0;
        int min = istarts(nm, "min-"), max = istarts(nm, "max-");
        const char *b = min || max ? nm + 4 : istarts(nm, "-webkit-min-") ? nm + 12 : nm;
        float v = mq_value(p, b, &ok);
        if (ok) {
            if (n == 1) return v != 0;
            if (n < 3) return 0;
            float q = n >= 5 && t[3].ch == '/' && t[4].v ? t[2].v / t[4].v : mq_px(&t[2]);
            return min ? v >= q - 0.001f : max ? v <= q + 0.001f : fabsf(v - q) < 0.01f;
        }
        if (ieq(nm, "orientation")) return kw == (p->vw > p->vh ? K_landscape : K_portrait);
        if (ieq(nm, "hover") || ieq(nm, "any-hover")) return n == 1 || kw == K_hover;
        if (ieq(nm, "pointer") || ieq(nm, "any-pointer")) return n == 1 || kw == K_fine;
        if (ieq(nm, "prefers-color-scheme")) return n == 1 || kw == K_light;
        if (ieq(nm, "prefers-reduced-motion")) return n == 1 || kw == K_reduce;
        if (ieq(nm, "color") || ieq(nm, "min-color")) return 1;
        if (ieq(nm, "scripting")) return n == 1 || (n > 2 && t[2].s && ieq(t[2].s, p->scripts_on ? "enabled" : "none"));
        if (ieq(nm, "min-device-pixel-ratio") || ieq(nm, "-webkit-min-device-pixel-ratio")) return n > 2 && t[2].v <= 1;
        if (ieq(nm, "display-mode")) return n > 2 && t[2].s && ieq(t[2].s, "browser");
        if (ieq(nm, "forced-colors") || ieq(nm, "prefers-contrast")) return kw == K_none || kw == K_no_preference;
        return 0;
    }
    /* ranges: width >= 600px, 400px <= width <= 700px */
    int i = 0;
    if (t[0].t == TK_IDENT) { float v = mq_value(p, t[0].s, &ok); i = 1; int op = mq_op(t, &i, n); return ok && op && i < n && mq_cmp(v, op, mq_px(&t[i])); }
    float a = mq_px(&t[0]);
    i = 1;
    int o1 = mq_op(t, &i, n);
    if (!o1 || i >= n || t[i].t != TK_IDENT) return 0;
    float v = mq_value(p, t[i].s, &ok);
    i++;
    if (!ok || !mq_cmp(a, o1, v)) return 0;
    int o2 = mq_op(t, &i, n);
    return !o2 || (i < n && mq_cmp(v, o2, mq_px(&t[i])));
}
static int supports_ok(Page *p, const Tok *t, int n)
{
    if (n >= 3 && t[0].t == TK_IDENT && t[1].t == TK_COLON) {
        int pr = css_prop(t[0].s, t[0].n), kw = t[2].kw;
        (void)p;
        if (!pr) return 0;
        if (pr == P_display) return kw && kw != K_subgrid;
        if (pr == P_CUSTOM) return 1;
        if (t[2].t == TK_IDENT && !kw && !t[2].iscol && pr != P_font_family) return 0;
        for (int i = 2; i < n; i++) if (t[i].kw == K_subgrid || (t[i].t == TK_FUNC && !t[i].kw)) return 0;
        return 1;
    }
    return 0;
}
/* a condition: not / and / or, parentheses, types; sup: @supports instead of @media */
static int mq_cond(Page *p, const Tok *t, int n, int sup, int depth)
{
    int i = 0, res = 1, op = K_and, neg = 0, any = 0;
    if (depth > 16) return 0;
    while (i < n) {
        int v;
        if (t[i].t == TK_IDENT && (t[i].kw == K_and || t[i].kw == K_or)) { op = t[i].kw; i++; continue; }
        if (t[i].t == TK_IDENT && t[i].kw == K_not) { neg = !neg; i++; continue; }
        if (t[i].t == TK_IDENT && t[i].kw == K_only) { i++; continue; }
        if (t[i].t == TK_LP || t[i].t == TK_FUNC) {
            int d = 1, e = i + 1;
            while (e < n && d) { if (t[e].t == TK_LP || t[e].t == TK_FUNC) d++; else if (t[e].t == TK_RP) d--; e++; }
            int in = i + 1, len = e - 1 - in;
            if (t[i].t == TK_FUNC) v = t[i].kw == K_selector;
            else if (len > 0 && (t[in].t == TK_LP || t[in].t == TK_FUNC || (t[in].t == TK_IDENT && t[in].kw == K_not))) v = mq_cond(p, t + in, len, sup, depth + 1);
            else v = sup ? supports_ok(p, t + in, len) : mq_feature(p, t + in, len);
            i = e;
        } else if (t[i].t == TK_IDENT) { v = t[i].kw == K_all || t[i].kw == K_screen; i++; }
        else return 0;
        if (neg) { v = !v; if (sup || t[imax(0, i - 1)].t == TK_RP) neg = 0; }
        res = !any ? v : op == K_or ? res || v : res && v;
        any = 1;
    }
    return res;
}
int css_media_ok(Page *p, Media *m)
{
    for (; m; m = m->outer) {
        int any = m->ntok == 0;
        for (int i = 0, b = 0, d = 0; i <= m->ntok && !any; i++) {
            if (i < m->ntok) { int t = m->tok[i].t; if (t == TK_LP || t == TK_FUNC) d++; else if (t == TK_RP) d--; }
            if (i == m->ntok || (m->tok[i].t == TK_COMMA && d <= 0)) {
                int neg = b < i && m->tok[b].kw == K_not && b + 1 < i && m->tok[b + 1].t == TK_IDENT;      /* "not screen and (...)": all of it */
                any = i > b && (neg ? !mq_cond(p, m->tok + b + 1, i - b - 1, 0, 0) : mq_cond(p, m->tok + b, i - b, 0, 0));
                b = i + 1;
            }
        }
        if (!any) return 0;
    }
    return 1;
}
int css_media_text(Page *p, const char *s)
{
    Arena a = { &p->mem, NULL, 0 };
    Media m = { NULL, NULL, 0 };
    m.tok = css_tokens(&a, s, (int)strlen(s), &m.ntok, NULL);
    int r = css_media_ok(p, &m);
    arena_free(&a);
    return r;
}

/* ---- rules ------------------------------------------------------------------------------------------- */
typedef struct { Page *p; Arena *a; Sheet *sh; Tok *t; int n; int depth; } Rs;
static int block_end(const Tok *t, int i, int n)            /* i: just after '{' -> the index of its '}' */
{
    int d = 0;
    for (; i < n; i++) { if (t[i].t == TK_LC) d++; else if (t[i].t == TK_RC) { if (!d) return i; d--; } }
    return n;
}
static int has_var(const Tok *t, int n) { for (int i = 0; i < n; i++) if (t[i].t == TK_FUNC && (t[i].kw == K_var || t[i].kw == K_env)) return 1; return 0; }
static int one_decl(Page *p, Arena *a, Tok *t, int n, Decl *d)
{
    if (n < 2 || t[0].t != TK_IDENT || t[1].t != TK_COLON) return 0;
    int pr = css_prop(t[0].s, t[0].n);
    if (!pr) return 0;
    (void)a;
    memset(d, 0, sizeof *d);
    d->prop = (short)pr;
    d->tok = t + 2; d->ntok = n - 2;
    if (d->ntok >= 2 && t[n - 1].t == TK_IDENT && t[n - 1].kw == K_important && t[n - 2].t == TK_DELIM && t[n - 2].ch == '!') { d->important = 1; d->ntok -= 2; }
    if (pr == P_CUSTOM) d->custom = name_of(&p->names, t[0].s, t[0].n);
    else if (!d->ntok) return 0;
    d->has_var = (u8)has_var(d->tok, d->ntok);
    return 1;
}
/* declarations in t[i..end); nested rules are given to `nest` (their start) or skipped */
static int decls(Page *p, Arena *a, Tok *t, int i, int end, Decl *out, int cap, int *nested, int *nn)
{
    int k = 0;
    while (i < end) {
        if (t[i].t == TK_SEMI || t[i].t == TK_RC) { i++; continue; }
        int e = i, d = 0, brace = 0;
        while (e < end) {
            int c = t[e].t;
            if (c == TK_LP || c == TK_FUNC || c == TK_LB) d++;
            else if ((c == TK_RP || c == TK_RB) && d) d--;
            else if (c == TK_SEMI && !d) break;
            else if (c == TK_LC) { brace = 1; break; }
            e++;
        }
        if (brace && !(t[i].t == TK_IDENT && t[i].n > 2 && t[i].s[0] == '-' && t[i].s[1] == '-' && i + 1 < end && t[i + 1].t == TK_COLON)) {
            if (nested && *nn < 256) nested[(*nn)++] = i;
            i = block_end(t, e + 1, end) + 1;
            continue;
        }
        if (brace) { e = block_end(t, e + 1, end) + 1; while (e < end && t[e].t != TK_SEMI) e++; }
        if (k < cap && one_decl(p, a, t + i, e - i, &out[k])) k++;
        i = e + 1;
    }
    return k;
}
static void rules(Rs *r, int i, int end, Media *md, Sel *up);
/* "&" of nested rules: the selectors of the outer rule become :is(...) */
static Tok *nest_tokens(Rs *r, int b, int e, int *n)
{
    int amp = 0;
    for (int i = b; i < e; i++) amp |= r->t[i].t == TK_DELIM && r->t[i].ch == '&';
    int cap = (e - b) * 4 + 8, k = 0;
    Tok *o = aa(r->a, (size_t)cap * sizeof *o);
    int start = 1;
    for (int i = b; i < e && k < cap - 6; i++) {
        Tok *t = &r->t[i];
        if (start && !amp) { memset(&o[k], 0, sizeof *o); o[k].t = TK_DELIM; o[k].ch = '&'; o[k++].ws = 1; }
        start = 0;
        o[k] = *t;
        if (!amp && i == b) o[k].ws = 1;
        k++;
        if (t->t == TK_COMMA) start = 1;
    }
    memset(&o[k], 0, sizeof *o);
    *n = k;
    return o;
}
static void add_rule(Rs *r, Sel *s, Decl *d, int nd, Media *md)
{
    Sheet *sh = r->sh;
    GROW(&r->p->mem, sh->rules, sh->nrules, sh->caprules);
    Rule *x = &sh->rules[sh->nrules];
    x->sel = s; x->decl = d; x->ndecl = nd; x->spec = s->spec; x->order = sh->nrules; x->media = md;
    sh->nrules++;
}
static Sel *parse_prelude(Rs *r, int b, int e, Sel *up)
{
    Ps s = { r->p, r->a, r->t, b, e, 0 };
    if (!up) return sel_list(&s, e, 0);
    /* replace "&" by a fresh compound that matches the outer selectors */
    int n;
    s.t = nest_tokens(r, b, e, &n);
    s.i = 0; s.n = n;
    Sel *first = NULL, **at = &first;
    u32 mx = 0;
    for (Sel *q = up; q; q = q->next) if (q->spec > mx) mx = q->spec;
    int i = 0;
    while (i < n) {
        int f = i, d = 0;
        while (f < n && !(s.t[f].t == TK_COMMA && !d)) { if (s.t[f].t == TK_LP || s.t[f].t == TK_FUNC || s.t[f].t == TK_LB) d++; else if (s.t[f].t == TK_RP || s.t[f].t == TK_RB) d--; f++; }
        /* "&" becomes "*" here and gets its :is() afterwards */
        int amps = 0;
        for (int k = i; k < f; k++) if (s.t[k].t == TK_DELIM && s.t[k].ch == '&') { s.t[k].ch = '*'; s.t[k].col = 0x26; amps++; }
        s.i = i; s.n = f; s.depth = 0;
        Sel *one = sel_one(&s, f, 0);
        if (!one || !amps) return NULL;
        for (Comp *q = one->right; q; q = q->left) for (int k = 0; k < q->n; k++) if (q->s[k].k == S_ANY) { q->s[k].k = S_IS; q->s[k].sub = up; }     /* (a real "*" in a nested selector with "&" is taken for one as well) */
        one->spec += mx;
        *at = one; at = &one->next;
        i = f + 1;
    }
    return first;
}
static void style_rule(Rs *r, int b, int lc, int end, Media *md, Sel *up)
{
    int e = block_end(r->t, lc + 1, end), nested[256], nn = 0;
    Sel *s = parse_prelude(r, b, lc, up);
    if (!s) return;
    int max = 1;
    for (int i = lc + 1; i < e; i++) max += r->t[i].t == TK_SEMI;
    Decl *d = aa(r->a, (size_t)max * sizeof *d);
    int nd = decls(r->p, r->a, r->t, lc + 1, e, d, max, nested, &nn);
    if (nd) for (Sel *q = s; q; q = q->next) if (q->pseudo != 3) add_rule(r, q, d, nd, md);
    if (++r->depth < 12) for (int k = 0; k < nn; k++) {
        int i = nested[k], c = i;
        while (c < e && r->t[c].t != TK_LC) c++;
        int f = block_end(r->t, c + 1, e);
        if (r->t[i].t == TK_AT) {
            Media *m2 = md;
            if (ieq(r->t[i].s, "media")) { m2 = aa(r->a, sizeof *m2); m2->outer = md; m2->tok = r->t + i + 1; m2->ntok = c - i - 1; }
            else if (ieq(r->t[i].s, "supports")) { if (!mq_cond(r->p, r->t + i + 1, c - i - 1, 1, 0)) continue; }
            else if (!ieq(r->t[i].s, "layer")) continue;
            Decl *d2 = aa(r->a, (size_t)(f - c + 1) * sizeof *d2);
            int n2 = decls(r->p, r->a, r->t, c + 1, f, d2, f - c + 1, NULL, NULL);
            if (n2) for (Sel *q = s; q; q = q->next) if (q->pseudo != 3) add_rule(r, q, d2, n2, m2);
        } else style_rule(r, i, c, e, md, s);
    }
    r->depth--;
}
static void rules(Rs *r, int i, int end, Media *md, Sel *up)
{
    if (++r->depth > 16) { r->depth--; return; }
    while (i < end) {
        Tok *t = &r->t[i];
        if (t->t == TK_SEMI || t->t == TK_RC) { i++; continue; }
        int lc = i;
        while (lc < end && r->t[lc].t != TK_LC && !(t->t == TK_AT && r->t[lc].t == TK_SEMI)) lc++;
        if (t->t == TK_AT) {
            if (lc >= end || r->t[lc].t == TK_SEMI) {
                if (ieq(t->s, "import") && i + 1 < end && (t[1].t == TK_URL || t[1].t == TK_STR) && r->sh->nimports < 32) {
                    Media m = { NULL, t + 2, lc - i - 2 };
                    int plain = 1;
                    for (int k = i + 2; k < lc; k++) if (r->t[k].t == TK_FUNC || (r->t[k].t == TK_IDENT && !r->t[k].kw && !ieq(r->t[k].s, "layer"))) plain = 0;
                    if (!plain || css_media_ok(r->p, &m)) {
                        char u[WEB_URL_MAX];
                        if (web_url_join(r->sh->url ? r->sh->url : r->p->base, t[1].s, u, sizeof u)) {
                            char **im = aa(r->a, (size_t)(r->sh->nimports + 1) * sizeof *im);
                            if (r->sh->nimports) memcpy(im, r->sh->imports, (size_t)r->sh->nimports * sizeof *im);
                            im[r->sh->nimports++] = astr(r->a, u, (int)strlen(u));
                            r->sh->imports = im;
                        }
                    }
                }
                i = lc + 1;
                continue;
            }
            int e = block_end(r->t, lc + 1, end);
            if (ieq(t->s, "media")) { Media *m = aa(r->a, sizeof *m); m->outer = md; m->tok = t + 1; m->ntok = lc - i - 1; rules(r, lc + 1, e, m, up); }
            else if (ieq(t->s, "supports")) { if (mq_cond(r->p, t + 1, lc - i - 1, 1, 0)) rules(r, lc + 1, e, md, up); }
            else if (ieq(t->s, "layer") || ieq(t->s, "container") || ieq(t->s, "scope")) { if (ieq(t->s, "layer")) rules(r, lc + 1, e, md, up); }
            i = e + 1;                                     /* @font-face, @keyframes, @page...: left out */
            continue;
        }
        if (lc >= end) return;
        style_rule(r, i, lc, end, md, up);
        i = block_end(r->t, lc + 1, end) + 1;
    }
    r->depth--;
}
Sheet *css_parse(Page *p, const char *s, int n, const char *url, int origin)
{
    Sheet *sh = wa(&p->mem, sizeof *sh);
    sh->a.m = &p->mem;
    sh->origin = origin;
    sh->url = url ? wdup(&p->mem, url) : NULL;
    Rs r = { p, &sh->a, sh, NULL, 0, 0 };
    r.t = css_tokens(&sh->a, s, n, &r.n, url ? url : p->base);
    rules(&r, 0, r.n, NULL, NULL);
    return sh;
}
void css_sheet_free(Page *p, Sheet *s)
{
    if (!s) return;
    arena_free(&s->a);
    wf(&p->mem, s->rules); wf(&p->mem, s->url); wf(&p->mem, s);
}
Decl *css_parse_decls(Page *p, Arena *a, const char *s, int n, const char *url, int *count)
{
    int nt;
    Tok *t = css_tokens(a, s, n, &nt, url);
    int max = 1;
    for (int i = 0; i < nt; i++) max += t[i].t == TK_SEMI;
    Decl *d = aa(a, (size_t)max * sizeof *d);
    *count = decls(p, a, t, 0, nt, d, max, NULL, NULL);
    return d;
}
