/*
 * html.c - character sets, character references, the tokenizer and the tree
 * builder. The tree building follows the HTML standard where pages depend on
 * it: implied html/head/body/tbody/tr, closing of p, li, dd, option, cells...,
 * content that is wrongly inside a table goes before it, formatting elements
 * (b, a, font...) are reopened and mis-nested ones sorted out with the
 * "adoption agency". Not done: frameset documents as such, template contents
 * in every corner case.
 */
#include "wint.h"
#include "tables.h"

/* ==== character sets ============================================================== */
static const struct { const char *n; int cp; } charsets[] = {       /* cp: 0 UTF-8, 1..: codepage[cp - 1], -1 UTF-16LE, -2 UTF-16BE */
    { "utf-8", 0 }, { "utf8", 0 }, { "unicode-1-1-utf-8", 0 }, { "iso-8859-1", 1 }, { "latin1", 1 }, { "latin-1", 1 }, { "us-ascii", 1 }, { "ascii", 1 }, { "windows-1252", 1 }, { "cp1252", 1 },
    { "windows-1250", 2 }, { "cp1250", 2 }, { "windows-1251", 3 }, { "cp1251", 3 }, { "windows-1253", 4 }, { "windows-1254", 5 }, { "iso-8859-2", 6 }, { "latin2", 6 }, { "iso-8859-5", 7 },
    { "iso-8859-7", 8 }, { "iso-8859-9", 9 }, { "iso-8859-15", 10 }, { "koi8-r", 11 }, { "koi8-u", 11 }, { "windows-1255", 12 }, { "windows-1256", 13 }, { "utf-16", -1 }, { "utf-16le", -1 }, { "utf-16be", -2 } };
static int charset_find(const char *s, int n)
{
    while (n && (is_ws((u8)*s) || *s == '"' || *s == '\'')) { s++; n--; }
    int k = 0;
    while (k < n && s[k] != '"' && s[k] != '\'' && s[k] != ';' && !is_ws((u8)s[k]) && s[k] != '>') k++;
    for (int i = 0; i < COUNT(charsets); i++) if ((int)strlen(charsets[i].n) == k && ieqn(charsets[i].n, s, k)) return charsets[i].cp;
    return -100;
}
static void decode_cp(int cp, const u8 *d, int n, Buf *b)
{
    if (cp == 0) {
        for (int i = 0; i < n; ) {
            int s = i;
            while (i < n && d[i] && d[i] < 0x80) i++;
            bput(b, d + s, i - s);
            if (i < n) { if (!d[i]) { butf(b, 0xFFFD); i++; } else butf(b, (u32)utf8_next((const char *)d, n, &i)); }
        }
    } else if (cp < 0) {
        for (int i = 0; i + 1 < n; i += 2) {
            u32 c = cp == -1 ? (u32)(d[i] | d[i + 1] << 8) : (u32)(d[i] << 8 | d[i + 1]);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) { u32 e = cp == -1 ? (u32)(d[i + 2] | d[i + 3] << 8) : (u32)(d[i + 2] << 8 | d[i + 3]); if (e >= 0xDC00 && e < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (e - 0xDC00); i += 2; } }
            butf(b, c ? c : 0xFFFD);
        }
    } else for (int i = 0; i < n; i++) { if (d[i] < 0x80) bch(b, d[i] ? d[i] : ' '); else butf(b, codepage[cp - 1][d[i] - 128]); }
}
int decode_charset(Mem *m, const u8 *d, int n, const char *cs, Buf *out) { (void)m; int cp = cs ? charset_find(cs, (int)strlen(cs)) : 0; if (cp == -100) cp = 0; if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) { d += 3; n -= 3; cp = 0; } decode_cp(cp, d, n, out); return cp; }
static const char *find_param(const char *s, int n, const char *what)
{
    int w = (int)strlen(what);
    for (int i = 0; i + w < n; i++) if (ieqn(s + i, what, w)) { int k = i + w; while (k < n && is_ws((u8)s[k])) k++; if (k < n && s[k] == '=') return s + k + 1; }
    return NULL;
}
char *html_decode(Page *p, const void *data, int len, const char *ctype, int *out_n)
{
    const u8 *d = data;
    const char *s = data, *q;
    int cp = -100;
    if (len >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) { cp = 0; d += 3; len -= 3; }
    else if (len >= 2 && d[0] == 0xFF && d[1] == 0xFE) { cp = -1; d += 2; len -= 2; }
    else if (len >= 2 && d[0] == 0xFE && d[1] == 0xFF) { cp = -2; d += 2; len -= 2; }
    if (cp == -100 && ctype && (q = find_param(ctype, (int)strlen(ctype), "charset"))) cp = charset_find(q, (int)strlen(q));
    if (cp == -100) {                                    /* <meta charset> or http-equiv in the first 2 KB */
        int n = imin(len, 2048);
        for (int i = 0; i + 5 < n; i++) if (s[i] == '<' && ieqn(s + i, "<meta", 5)) {
            int e = i;
            while (e < n && s[e] != '>') e++;
            if ((q = find_param(s + i, e - i, "charset"))) { cp = charset_find(q, (int)(s + e - q)); if (cp < 0) cp = cp == -100 ? cp : 0; break; }
            i = e;
        }
    }
    if (cp == -100) {                                    /* no word about it: UTF-8 if it is valid, else Windows-1252 */
        int bad = 0, i = 0;
        while (i < len && !bad) { int at = i; if (utf8_next(s, len, &i) == 0xFFFD && !(d[at] == 0xEF) && at < len - 3) bad = 1; }
        cp = bad ? 1 : 0;
    }
    Buf b = { &p->mem, NULL, 0, 0 };
    decode_cp(cp, d, len, &b);
    char *r = bdone(&b);
    *out_n = b.n;
    return r;
}

/* ==== character references ============================================================ */
int html_entity(const char *s, int n, char *out, int *used, int in_attr)
{
    if (n < 3 || s[0] != '&') return 0;
    if (s[1] == '#') {
        int i = 2, hex = 0, any = 0;
        u32 v = 0;
        if (i < n && (s[i] | 32) == 'x') { hex = 1; i++; }
        for (; i < n; i++, any = 1) {
            int c = lower((u8)s[i]), d = c >= '0' && c <= '9' ? c - '0' : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) break;
            if (v < 0x200000) v = v * (hex ? 16 : 10) + (u32)d;
        }
        if (!any) return 0;
        if (i < n && s[i] == ';') i++;
        *used = i;
        if (v >= 0x80 && v < 0xA0) v = codepage[0][v - 128];
        if (!v || v > 0x10FFFF) v = 0xFFFD;
        return utf8_put(out, v);
    }
    int k = 1;
    while (k < n && k < 32 && ((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= 'A' && s[k] <= 'Z') || (s[k] >= '0' && s[k] <= '9'))) k++;
    int semi = k < n && s[k] == ';', len = k - 1;
    for (int l = len; l >= 2; l--) {                       /* without ';' the old Latin-1 names count, also as a prefix */
        int lo = 0, hi = COUNT(entity) - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2, c = strncmp(entity[mid].n, s + 1, (size_t)l);
            if (!c && entity[mid].n[l]) c = 1;
            if (!c) {
                int full = semi && l == len, cp = entity[mid].c;
                if (!full && (cp > 255 || cp < 34 || strchr("!#$%()*+,./:;=?@[\\]^_`{|}'", cp))) break;
                if (!full && in_attr && l + 1 < n && (s[l + 1] == '=' || (s[l + 1] >= 'a' && s[l + 1] <= 'z') || (s[l + 1] >= 'A' && s[l + 1] <= 'Z') || (s[l + 1] >= '0' && s[l + 1] <= '9'))) return 0;
                *used = l + 1 + full;
                return utf8_put(out, (u32)cp);
            }
            if (c < 0) lo = mid + 1; else hi = mid - 1;
        }
    }
    return 0;
}

/* ==== the parser ============================================================================ */
enum { G_NONE, G_TEXT, G_START, G_END, G_COMMENT, G_DOCTYPE };
typedef struct { int k, name, self; char *s; int n; Attr *at; int nat, capat; } Token;
#define MAX_OPEN 500
struct Parser {
    Page *p; Mem *m;
    Buf in; int pos;                                       /* the input that is left; document.write goes in at pos */
    Node *root, *ctx;                                      /* the document, or the fragment and its context element */
    Node *open[MAX_OPEN + 8]; int nopen;
    Node *fmt[64]; int nfmt;                               /* active formatting elements; NULL is a marker */
    Node *head, *body, *form;
    int stage;                                             /* 0 before html, 1 before head, 2 in head, 3 after head, 4 in body, 5 after body */
    int frameset_ok, raw, raw_nl, done, foster;
    Node *wait;                                            /* a script to run */
    Token t;
};
Parser *parser_new(Page *p, Node *ctx)
{
    Parser *ps = wa(&p->mem, sizeof *ps);
    ps->p = p; ps->m = &p->mem; ps->in.m = &p->mem; ps->ctx = ctx;
    if (ctx) {
        ps->root = node_new(p, ND_FRAG, 0);
        ps->stage = 4;
        ps->open[ps->nopen++] = ps->root;
        if (!ctx->ns) switch (ctx->name) { case N_textarea: case N_title: case N_style: case N_script: case N_xmp: case N_iframe: case N_noembed: case N_noframes: ps->raw = ctx->name; break; case N_noscript: if (p->scripts_on) ps->raw = ctx->name; }
    } else ps->root = p->doc;
    return ps;
}
void parser_feed(Parser *ps, const char *s, int n) { bput(&ps->in, s, n); }
void parser_write(Parser *ps, const char *s, int n)
{
    if (n <= 0) return;
    int tail = ps->in.n - ps->pos;
    bput(&ps->in, s, n);                                   /* makes the room; then the tail moves behind it */
    memmove(ps->in.p + ps->pos + n, ps->in.p + ps->pos, (size_t)tail);
    memcpy(ps->in.p + ps->pos, s, (size_t)n);
}
/* the nodes the parser still holds on to (they must not be freed while a script waits) */
void parser_roots(Parser *ps, void (*fn)(Page *p, Node *n))
{
    if (!ps) return;
    for (int i = 0; i < ps->nopen; i++) fn(ps->p, ps->open[i]);
    for (int i = 0; i < ps->nfmt; i++) if (ps->fmt[i]) fn(ps->p, ps->fmt[i]);
    if (ps->head) fn(ps->p, ps->head);
    if (ps->body) fn(ps->p, ps->body);
    if (ps->form) fn(ps->p, ps->form);
    if (ps->root) fn(ps->p, ps->root);
}
Node *parser_root(Parser *ps) { return ps->root; }
int parser_done(Parser *ps) { return ps->done; }
static void tok_free(Parser *ps) { for (int i = 0; i < ps->t.nat; i++) wf(ps->m, ps->t.at[i].val); ps->t.nat = 0; wf(ps->m, ps->t.s); ps->t.s = NULL; ps->t.n = 0; ps->t.k = 0; ps->t.name = 0; ps->t.self = 0; }
void parser_free(Parser *ps) { if (!ps) return; tok_free(ps); wf(ps->m, ps->t.at); wf(ps->m, ps->in.p); wf(ps->m, ps); }

/* text with character references resolved, CR LF -> LF */
static char *cook(Mem *m, const char *s, int n, int in_attr, int ents, int *out)
{
    char *o = wa(m, (size_t)n + 8);
    int k = 0;
    for (int i = 0; i < n; ) {
        char c = s[i];
        if (c == '&' && ents) { int used = 0, w = html_entity(s + i, n - i, o + k, &used, in_attr); if (w) { k += w; i += used; continue; } }
        if (c == '\r') { o[k++] = '\n'; i += i + 1 < n && s[i + 1] == '\n' ? 2 : 1; continue; }
        o[k++] = c; i++;
    }
    o[k] = 0;
    if (out) *out = k;
    return o;
}
static int alpha(int c) { c |= 32; return c >= 'a' && c <= 'z'; }
/* the next token of the input into ps->t; 0 at the end */
static int next_token(Parser *ps)
{
    Token *t = &ps->t;
    tok_free(ps);
    const char *s = ps->in.p;
    int i = ps->pos, n = ps->in.n;
    if (i >= n) return 0;
    if (ps->raw) {                                         /* up to </name */
        int raw = ps->raw, e = i;
        const char *nm = name_str(&ps->p->names, raw);
        int nl = (int)strlen(nm);
        if (raw != N_plaintext) for (int esc = 0; e < n; e++) {
            if (raw == N_script && s[e] == '<' && e + 3 < n && !memcmp(s + e, "<!--", 4)) esc = 1;
            if (esc && s[e] == '-' && e + 2 < n && !memcmp(s + e, "-->", 3)) esc = 0;
            if (s[e] == '<' && e + 2 + nl <= n && s[e + 1] == '/' && ieqn(s + e + 2, nm, nl) && (e + 2 + nl >= n || is_ws((u8)s[e + 2 + nl]) || s[e + 2 + nl] == '>' || s[e + 2 + nl] == '/')) break;
        } else e = n;
        ps->raw = 0;
        if (e > i || e >= n) {
            t->k = G_TEXT;
            if (ps->raw_nl && i < e && s[i] == '\n') i++;
            ps->raw_nl = 0;
            t->s = cook(ps->m, s + i, e - i, 0, raw == N_textarea || raw == N_title, &t->n);
            ps->pos = e;
            return 1;
        }
    }
    if (s[i] == '<' && i + 1 < n) {
        int c = (u8)s[i + 1];
        if (c == '!') {
            if (i + 3 < n && s[i + 2] == '-' && s[i + 3] == '-') {
                int b = i + 4, e = b;
                if (b < n && s[b] == '>') { e = b; ps->pos = b + 1; }
                else {
                    while (e < n && !(s[e] == '-' && e + 2 < n && s[e + 1] == '-' && (s[e + 2] == '>' || (s[e + 2] == '!' && e + 3 < n && s[e + 3] == '>')))) e++;
                    ps->pos = e < n ? e + (s[e + 2] == '>' ? 3 : 4) : n;
                }
                t->k = G_COMMENT; t->s = wdupn(ps->m, s + b, imax(0, e - b)); t->n = imax(0, e - b);
                return 1;
            }
            int e = i + 2;
            if (n - i > 9 && ieqn(s + i + 2, "[CDATA[", 7) && ps->nopen && ps->open[ps->nopen - 1]->ns) {
                e = i + 9;
                while (e < n && !(s[e] == ']' && e + 2 < n && s[e + 1] == ']' && s[e + 2] == '>')) e++;
                t->k = G_TEXT; t->s = cook(ps->m, s + i + 9, e - i - 9, 0, 0, &t->n); ps->pos = imin(n, e + 3);
                return 1;
            }
            while (e < n && s[e] != '>') e++;
            if (n - i > 9 && ieqn(s + i + 2, "doctype", 7)) t->k = G_DOCTYPE; else t->k = G_COMMENT;
            t->s = wdupn(ps->m, s + i + 2, e - i - 2); t->n = e - i - 2;
            ps->pos = imin(n, e + 1);
            return 1;
        }
        if (c == '?') { int e = i + 1; while (e < n && s[e] != '>') e++; t->k = G_COMMENT; t->s = wdupn(ps->m, s + i + 1, e - i - 1); t->n = e - i - 1; ps->pos = imin(n, e + 1); return 1; }
        int end = c == '/';
        int b = i + 1 + end;
        if (end && b < n && !alpha((u8)s[b])) { int e = b; while (e < n && s[e] != '>') e++; t->k = G_COMMENT; t->s = wdupn(ps->m, s + b, e - b); t->n = e - b; ps->pos = imin(n, e + 1); return 1; }
        if (b < n && alpha((u8)s[b])) {
            char nm[128];
            int k = 0, e = b;
            while (e < n && !is_ws((u8)s[e]) && s[e] != '>' && s[e] != '/') { if (k < 127) nm[k++] = (char)lower((u8)s[e]); e++; }
            t->k = end ? G_END : G_START;
            t->name = name_of(&ps->p->names, nm, k);
            for (;;) {                                     /* attributes */
                while (e < n && (is_ws((u8)s[e]) || s[e] == '/')) { if (s[e] == '/' && e + 1 < n && s[e + 1] == '>') t->self = 1; e++; }
                if (e >= n || s[e] == '>') break;
                int as = e;
                if (s[e] == '=') e++;
                while (e < n && !is_ws((u8)s[e]) && s[e] != '=' && s[e] != '>' && s[e] != '/') e++;
                k = 0;
                for (int j = as; j < e && k < 127; j++) nm[k++] = (char)lower((u8)s[j]);
                int an = name_of(&ps->p->names, nm, k), vs = e, ve = e;
                int f = e;
                while (f < n && is_ws((u8)s[f])) f++;
                if (f < n && s[f] == '=') {
                    f++;
                    while (f < n && is_ws((u8)s[f])) f++;
                    if (f < n && (s[f] == '"' || s[f] == '\'')) { char q = s[f++]; vs = f; while (f < n && s[f] != q) f++; ve = f; e = imin(n, f + 1); }
                    else { vs = f; while (f < n && !is_ws((u8)s[f]) && s[f] != '>') f++; ve = f; e = f; }
                }
                int dup = 0;
                for (int j = 0; j < t->nat; j++) dup |= t->at[j].name == an;
                if (!dup && t->nat < 1000) { GROW(ps->m, t->at, t->nat, t->capat); t->at[t->nat].name = an; t->at[t->nat].val = NULL; t->nat++; t->at[t->nat - 1].val = cook(ps->m, s + vs, ve - vs, 1, 1, NULL); }
            }
            if (e >= n) { ps->pos = n; tok_free(ps); return 0; }     /* the file ends inside of a tag: dropped */
            ps->pos = e + 1;
            return 1;
        }
    }
    int e = i + 1;
    while (e < n && !(s[e] == '<' && (e + 1 >= n || alpha((u8)s[e + 1]) || s[e + 1] == '/' || s[e + 1] == '!' || s[e + 1] == '?'))) e++;
    t->k = G_TEXT; t->s = cook(ps->m, s + i, e - i, 0, 1, &t->n); ps->pos = e;
    return 1;
}

/* ---- the stack of open elements ---------------------------------------------------------- */
static Node *cur(Parser *ps) { return ps->open[ps->nopen - 1]; }
static int is_html(Node *n, int name) { return n->type == ND_ELEM && !n->ns && n->name == name; }
static int is_tablish(Node *n) { if (n->ns || n->type != ND_ELEM) return 0; switch (n->name) { case N_table: case N_tbody: case N_thead: case N_tfoot: case N_tr: return 1; } return 0; }
static int is_heading(int n) { return n == N_h1 || n == N_h2 || n == N_h3 || n == N_h4 || n == N_h5 || n == N_h6; }
static int is_format(int n) { switch (n) { case N_a: case N_b: case N_big: case N_code: case N_em: case N_font: case N_i: case N_nobr: case N_s: case N_small: case N_strike: case N_strong: case N_tt: case N_u: return 1; } return 0; }
static int is_special(Node *n)
{
    if (n->type != ND_ELEM) return 1;
    if (n->ns) return n->name == N_foreignobject || n->name == N_desc || n->name == N_title;
    if (is_heading(n->name)) return 1;
    switch (n->name) {
    case N_address: case N_applet: case N_area: case N_article: case N_aside: case N_base: case N_blockquote: case N_body: case N_br: case N_button: case N_caption: case N_center: case N_col:
    case N_colgroup: case N_dd: case N_details: case N_dir: case N_div: case N_dl: case N_dt: case N_embed: case N_fieldset: case N_figcaption: case N_figure: case N_footer: case N_form: case N_frame:
    case N_frameset: case N_head: case N_header: case N_hgroup: case N_hr: case N_html: case N_iframe: case N_img: case N_input: case N_li: case N_link: case N_listing: case N_main: case N_marquee:
    case N_menu: case N_meta: case N_nav: case N_noembed: case N_noframes: case N_noscript: case N_object: case N_ol: case N_p: case N_param: case N_plaintext: case N_pre: case N_script: case N_section:
    case N_select: case N_source: case N_style: case N_summary: case N_table: case N_tbody: case N_td: case N_template: case N_textarea: case N_tfoot: case N_th: case N_thead: case N_title: case N_tr:
    case N_track: case N_ul: case N_wbr: case N_xmp: return 1;
    }
    return 0;
}
enum { SC_DEFAULT, SC_LIST, SC_BUTTON, SC_TABLE, SC_SELECT };
static int in_scope(Parser *ps, int name, int kind)
{
    for (int i = ps->nopen - 1; i >= 0; i--) {
        Node *n = ps->open[i];
        if (n->type != ND_ELEM) return 0;
        if (n->ns) { if (n->name == N_foreignobject) return 0; continue; }
        if (n->name == name || (name == N_h1 && is_heading(n->name))) return 1;
        if (kind == SC_SELECT) { if (n->name != N_option && n->name != N_optgroup) return 0; continue; }
        if (n->name == N_table || n->name == N_html || n->name == N_template) return 0;
        if (kind == SC_TABLE) continue;
        switch (n->name) { case N_applet: case N_caption: case N_td: case N_th: case N_marquee: case N_object: return 0; }
        if (kind == SC_LIST && (n->name == N_ol || n->name == N_ul)) return 0;
        if (kind == SC_BUTTON && n->name == N_button) return 0;
    }
    return 0;
}
static void pop(Parser *ps) { if (ps->nopen > 1) ps->nopen--; }
static void pop_until(Parser *ps, int name) { while (ps->nopen > 1) { Node *n = cur(ps); ps->nopen--; if (is_html(n, name) || (name == N_h1 && !n->ns && is_heading(n->name))) break; } }
static void implied_ends(Parser *ps, int except)
{
    for (;;) {
        Node *n = cur(ps);
        if (n->type != ND_ELEM || n->ns || n->name == except) return;
        switch (n->name) { case N_dd: case N_dt: case N_li: case N_optgroup: case N_option: case N_p: case N_rb: case N_rp: case N_rt: case N_rtc: pop(ps); break; default: return; }
    }
}
static void fmt_clear(Parser *ps) { while (ps->nfmt) if (!ps->fmt[--ps->nfmt]) break; }
static void fmt_marker(Parser *ps) { if (ps->nfmt < 64) ps->fmt[ps->nfmt++] = NULL; }

/* where a new node goes: the current element, or before the table it wrongly stands in */
static void place(Parser *ps, Node *target, Node **parent, Node **before)
{
    *before = NULL;
    if (ps->foster && is_tablish(target)) {
        for (int i = ps->nopen - 1; i >= 0; i--) if (is_html(ps->open[i], N_table)) {
            if (ps->open[i]->parent) { *parent = ps->open[i]->parent; *before = ps->open[i]; }
            else *parent = ps->open[i ? i - 1 : 0];
            return;
        }
        *parent = ps->open[0];
        return;
    }
    *parent = target->tmpl ? target->tmpl : target;
}
static void put(Parser *ps, Node *n) { Node *pa, *be; place(ps, cur(ps), &pa, &be); node_insert(pa, n, be); }
static Node *make(Parser *ps, int ns)
{
    Token *t = &ps->t;
    Node *n = node_new(ps->p, ND_ELEM, t->name);
    n->ns = (u8)ns;
    n->parser_made = !ps->ctx;
    for (int i = 0; i < t->nat; i++) attr_set(n, t->at[i].name, t->at[i].val);
    if (n->name == N_template && !ns) n->tmpl = node_new(ps->p, ND_FRAG, 0);
    if (ps->form && !ps->ctx && (n->name == N_input || n->name == N_button || n->name == N_select || n->name == N_textarea)) n->form_owner = ps->form;
    return n;
}
static Node *insert_elem(Parser *ps, Node *n)
{
    put(ps, n);
    if (ps->nopen >= MAX_OPEN) return n;                   /* too deep: what follows becomes its sibling */
    ps->open[ps->nopen++] = n;
    return n;
}
static Node *insert_name(Parser *ps, int name) { Node *n = node_new(ps->p, ND_ELEM, name); n->parser_made = !ps->ctx; return insert_elem(ps, n); }
static void insert_text(Parser *ps, const char *s, int n)
{
    if (n <= 0) return;
    Node *pa, *be;
    place(ps, cur(ps), &pa, &be);
    if (pa->type == ND_DOC) return;
    Node *last = be ? be->prev : pa->last;
    if (last && last->type == ND_TEXT) {
        last->text = wr(ps->m, last->text, (size_t)last->len + (size_t)n + 1);
        memcpy(last->text + last->len, s, (size_t)n);
        last->len += n; last->text[last->len] = 0;
        return;
    }
    node_insert(pa, node_text(ps->p, s, n), be);
}
static int open_index(Parser *ps, Node *n) { for (int i = ps->nopen - 1; i >= 0; i--) if (ps->open[i] == n) return i; return -1; }
static int fmt_index(Parser *ps, Node *n) { for (int i = ps->nfmt - 1; i >= 0; i--) if (ps->fmt[i] == n) return i; return -1; }
static void fmt_drop(Parser *ps, int i) { memmove(ps->fmt + i, ps->fmt + i + 1, (size_t)(ps->nfmt - i - 1) * sizeof ps->fmt[0]); ps->nfmt--; }
static void open_drop(Parser *ps, int i) { memmove(ps->open + i, ps->open + i + 1, (size_t)(ps->nopen - i - 1) * sizeof ps->open[0]); ps->nopen--; }
static void fmt_push(Parser *ps, Node *n)
{
    int same = 0, first = -1;
    for (int i = ps->nfmt - 1; i >= 0 && ps->fmt[i]; i--) {
        Node *f = ps->fmt[i];
        if (f->name != n->name || f->nattrs != n->nattrs) continue;
        int eq = 1;
        for (int k = 0; k < n->nattrs && eq; k++) { const char *v = attr(f, n->attrs[k].name); eq = v && !strcmp(v, n->attrs[k].val); }
        if (eq) { same++; first = i; }
    }
    if (same >= 3) fmt_drop(ps, first);
    if (ps->nfmt >= 64) fmt_drop(ps, 0);
    ps->fmt[ps->nfmt++] = n;
}
static void reconstruct(Parser *ps)
{
    int i = ps->nfmt - 1;
    if (i < 0 || !ps->fmt[i] || open_index(ps, ps->fmt[i]) >= 0) return;
    while (i > 0 && ps->fmt[i - 1] && open_index(ps, ps->fmt[i - 1]) < 0) i--;
    for (; i < ps->nfmt; i++) ps->fmt[i] = insert_elem(ps, node_clone(ps->fmt[i], 0));
}
static void other_end(Parser *ps, int name)
{
    for (int i = ps->nopen - 1; i > 0; i--) {
        Node *n = ps->open[i];
        if (n->type == ND_ELEM && n->name == name) { implied_ends(ps, name); i = open_index(ps, n); if (i > 0) ps->nopen = i; return; }
        if (is_special(n)) return;
    }
}
/* the end of a formatting element, however badly nested (HTML standard, "adoption agency algorithm") */
static void adoption(Parser *ps, int name)
{
    if (is_html(cur(ps), name) && fmt_index(ps, cur(ps)) < 0) { pop(ps); return; }
    for (int outer = 0; outer < 8; outer++) {
        int fi = -1;
        for (int i = ps->nfmt - 1; i >= 0 && ps->fmt[i]; i--) if (ps->fmt[i]->name == name) { fi = i; break; }
        if (fi < 0) { other_end(ps, name); return; }
        Node *fe = ps->fmt[fi];
        int oi = open_index(ps, fe);
        if (oi < 0) { fmt_drop(ps, fi); return; }
        if (!in_scope(ps, name, SC_DEFAULT)) return;
        int bi = -1;
        for (int i = oi + 1; i < ps->nopen; i++) if (is_special(ps->open[i])) { bi = i; break; }
        if (bi < 0) { ps->nopen = oi; if (!ps->nopen) ps->nopen = 1; fmt_drop(ps, fi); return; }
        Node *fb = ps->open[bi], *anc = ps->open[oi ? oi - 1 : 0], *last = fb;
        int mark = fi, ni = bi;
        for (int inner = 1;; inner++) {
            ni--;
            Node *nd = ps->open[ni];
            if (nd == fe) break;
            int nfi = fmt_index(ps, nd);
            if (inner > 3 && nfi >= 0) { fmt_drop(ps, nfi); if (nfi < mark) mark--; nfi = -1; }
            if (nfi < 0) { open_drop(ps, ni); continue; }
            Node *c = node_clone(nd, 0);
            ps->fmt[nfi] = c; ps->open[ni] = c;
            if (last == fb) mark = nfi + 1;
            node_append(c, last);
            last = c;
        }
        Node *pa, *be;
        int fo = ps->foster;
        ps->foster = 1;
        place(ps, anc, &pa, &be);
        ps->foster = fo;
        if (node_in(pa, last)) return;
        node_insert(pa, last, be);
        Node *c = node_clone(fe, 0);
        while (fb->first) node_append(c, fb->first);
        node_append(fb, c);
        fi = fmt_index(ps, fe);
        if (fi >= 0) { fmt_drop(ps, fi); if (fi < mark) mark--; }
        if (mark > ps->nfmt) mark = ps->nfmt;
        if (ps->nfmt < 64) { memmove(ps->fmt + mark + 1, ps->fmt + mark, (size_t)(ps->nfmt - mark) * sizeof ps->fmt[0]); ps->fmt[mark] = c; ps->nfmt++; }
        oi = open_index(ps, fe);
        if (oi >= 0) open_drop(ps, oi);
        bi = open_index(ps, fb);
        if (ps->nopen < MAX_OPEN + 4) { memmove(ps->open + bi + 2, ps->open + bi + 1, (size_t)(ps->nopen - bi - 1) * sizeof ps->open[0]); ps->open[bi + 1] = c; ps->nopen++; }
    }
}

/* ---- the tree ------------------------------------------------------------------------------------ */
static void need_html(Parser *ps)
{
    if (ps->nopen) return;
    Node *h = node_new(ps->p, ND_ELEM, N_html);
    node_append(ps->root, h);
    ps->open[ps->nopen++] = h;
    ps->stage = 1;
}
static int in_tmpl(Parser *ps) { for (int i = ps->nopen - 1; i > 0; i--) if (is_html(ps->open[i], N_template)) return 1; return 0; }
static void need_head(Parser *ps) { need_html(ps); if (ps->stage < 2) { ps->head = insert_name(ps, N_head); ps->stage = 2; } }
static void need_body(Parser *ps)
{
    need_head(ps);
    if (ps->stage < 4) { ps->nopen = 1; ps->body = insert_name(ps, N_body); ps->stage = 4; ps->frameset_ok = 1; }
    if (ps->stage == 5) ps->stage = 4;
}
static void close_p(Parser *ps) { if (in_scope(ps, N_p, SC_BUTTON)) { implied_ends(ps, N_p); pop_until(ps, N_p); } }
static void start_raw(Parser *ps, int name) { ps->raw = name; ps->raw_nl = 0; }
/* the innermost part of a table that is open: its name, or 0 */
static int table_ctx(Parser *ps)
{
    for (int i = ps->nopen - 1; i >= 0; i--) {
        Node *n = ps->open[i];
        if (n->type != ND_ELEM) { if (n->type == ND_FRAG && ps->ctx && !ps->ctx->ns) switch (ps->ctx->name) { case N_table: case N_tbody: case N_thead: case N_tfoot: case N_tr: case N_colgroup: return ps->ctx->name; } return 0; }
        if (n->ns) continue;
        switch (n->name) { case N_table: case N_tr: case N_caption: case N_colgroup: case N_select: return n->name; case N_tbody: case N_thead: case N_tfoot: return N_tbody; case N_td: case N_th: return N_td; case N_template: return 0; }
    }
    return 0;
}
static void clear_to(Parser *ps, int a)                      /* pops to table (0), section (1) or row (2) */
{
    while (ps->nopen > 1) { Node *n = cur(ps); if (is_html(n, N_table) || is_html(n, N_template) || (a >= 1 && (is_html(n, N_tbody) || is_html(n, N_thead) || is_html(n, N_tfoot))) || (a == 2 && is_html(n, N_tr))) break; pop(ps); }
}
static void close_cell(Parser *ps) { implied_ends(ps, 0); while (ps->nopen > 1) { Node *n = cur(ps); pop(ps); if (is_html(n, N_td) || is_html(n, N_th)) break; } fmt_clear(ps); }
static void end_script(Parser *ps, Node *n) { if (n && n->name == N_script && !n->ns && !ps->ctx) ps->wait = n; }

static void start_tag(Parser *ps);
static void body_start(Parser *ps)
{
    Token *t = &ps->t;
    int n = t->name;
    Node *e;
    switch (n) {
    case N_html: case N_head: return;
    case N_body: if (ps->body) for (int i = 0; i < t->nat; i++) if (!attr(ps->body, t->at[i].name)) attr_set(ps->body, t->at[i].name, t->at[i].val); return;
    case N_frameset: case N_frame: case N_caption: case N_col: case N_colgroup: case N_tbody: case N_td: case N_tfoot: case N_th: case N_thead: case N_tr: if (n == N_frame) { put(ps, make(ps, 0)); } return;
    case N_base: case N_basefont: case N_bgsound: case N_link: case N_meta: put(ps, make(ps, 0)); return;
    case N_title: case N_noframes: case N_style: case N_script: case N_xmp: case N_iframe: case N_noembed:
        if (n == N_xmp) { close_p(ps); reconstruct(ps); }
        insert_elem(ps, make(ps, 0)); start_raw(ps, n); return;
    case N_noscript: if (ps->p->scripts_on) { insert_elem(ps, make(ps, 0)); start_raw(ps, n); return; } reconstruct(ps); insert_elem(ps, make(ps, 0)); return;
    case N_template: insert_elem(ps, make(ps, 0)); fmt_marker(ps); return;
    case N_address: case N_article: case N_aside: case N_blockquote: case N_center: case N_details: case N_dialog: case N_dir: case N_div: case N_dl: case N_fieldset: case N_figcaption: case N_figure:
    case N_footer: case N_header: case N_hgroup: case N_main: case N_menu: case N_nav: case N_ol: case N_p: case N_search: case N_section: case N_summary: case N_ul:
        close_p(ps); insert_elem(ps, make(ps, 0)); return;
    case N_h1: case N_h2: case N_h3: case N_h4: case N_h5: case N_h6: close_p(ps); if (is_heading(cur(ps)->name) && !cur(ps)->ns) pop(ps); insert_elem(ps, make(ps, 0)); return;
    case N_pre: case N_listing: close_p(ps); insert_elem(ps, make(ps, 0)); if (ps->pos < ps->in.n && ps->in.p[ps->pos] == '\r') ps->pos++; if (ps->pos < ps->in.n && ps->in.p[ps->pos] == '\n') ps->pos++; return;
    case N_form: if (ps->form && !ps->ctx) return; close_p(ps); e = insert_elem(ps, make(ps, 0)); if (!ps->ctx) ps->form = e; return;
    case N_li: case N_dd: case N_dt:
        for (int i = ps->nopen - 1; i > 0; i--) {
            Node *o = ps->open[i];
            if (!o->ns && ((n == N_li && o->name == N_li) || (n != N_li && (o->name == N_dd || o->name == N_dt)))) { implied_ends(ps, o->name); pop_until(ps, o->name); break; }
            if (is_special(o) && o->name != N_address && o->name != N_div && o->name != N_p) break;
        }
        close_p(ps); insert_elem(ps, make(ps, 0)); return;
    case N_plaintext: close_p(ps); insert_elem(ps, make(ps, 0)); start_raw(ps, n); return;
    case N_button: if (in_scope(ps, N_button, SC_DEFAULT)) { implied_ends(ps, 0); pop_until(ps, N_button); } reconstruct(ps); insert_elem(ps, make(ps, 0)); return;
    case N_a:
        for (int i = ps->nfmt - 1; i >= 0 && ps->fmt[i]; i--) if (ps->fmt[i]->name == N_a) { Node *o = ps->fmt[i]; adoption(ps, N_a); int k = fmt_index(ps, o); if (k >= 0) fmt_drop(ps, k); k = open_index(ps, o); if (k > 0) open_drop(ps, k); break; }
        reconstruct(ps); fmt_push(ps, insert_elem(ps, make(ps, 0))); return;
    case N_nobr: reconstruct(ps); if (in_scope(ps, N_nobr, SC_DEFAULT)) { adoption(ps, N_nobr); reconstruct(ps); } fmt_push(ps, insert_elem(ps, make(ps, 0))); return;
    case N_applet: case N_marquee: case N_object: reconstruct(ps); insert_elem(ps, make(ps, 0)); fmt_marker(ps); return;
    case N_table: if (!ps->p->quirks) close_p(ps); insert_elem(ps, make(ps, 0)); return;
    case N_area: case N_br: case N_embed: case N_img: case N_keygen: case N_wbr: case N_input: reconstruct(ps); put(ps, make(ps, 0)); return;
    case N_image: t->name = N_img; reconstruct(ps); put(ps, make(ps, 0)); return;
    case N_param: case N_source: case N_track: put(ps, make(ps, 0)); return;
    case N_hr: close_p(ps); put(ps, make(ps, 0)); return;
    case N_textarea: insert_elem(ps, make(ps, 0)); start_raw(ps, n); ps->raw_nl = 1; return;
    case N_select: reconstruct(ps); insert_elem(ps, make(ps, 0)); return;
    case N_optgroup: case N_option: if (is_html(cur(ps), N_option)) pop(ps); reconstruct(ps); insert_elem(ps, make(ps, 0)); return;
    case N_rb: case N_rtc: case N_rp: case N_rt: implied_ends(ps, n == N_rp || n == N_rt ? N_rtc : 0); insert_elem(ps, make(ps, 0)); return;
    case N_svg: case N_math: reconstruct(ps); e = make(ps, 1); if (t->self) put(ps, e); else insert_elem(ps, e); return;
    }
    if (is_format(n)) { reconstruct(ps); fmt_push(ps, insert_elem(ps, make(ps, 0))); return; }
    reconstruct(ps);
    insert_elem(ps, make(ps, 0));
}
static void in_select_start(Parser *ps)
{
    int n = ps->t.name;
    if (n == N_option) { if (is_html(cur(ps), N_option)) pop(ps); insert_elem(ps, make(ps, 0)); }
    else if (n == N_optgroup || n == N_hr) { if (is_html(cur(ps), N_option)) pop(ps); if (is_html(cur(ps), N_optgroup)) pop(ps); if (n == N_hr) put(ps, make(ps, 0)); else insert_elem(ps, make(ps, 0)); }
    else if (n == N_script || n == N_template) body_start(ps);
    else if (n == N_select) pop_until(ps, N_select);
    else if (n == N_input || n == N_textarea || n == N_button || n == N_keygen || n == N_tr || n == N_td || n == N_th || n == N_tbody || n == N_table || n == N_caption || n == N_thead || n == N_tfoot) { pop_until(ps, N_select); start_tag(ps); }
}
static int foreign_breakout(Parser *ps)
{
    switch (ps->t.name) {
    case N_b: case N_big: case N_blockquote: case N_body: case N_br: case N_center: case N_code: case N_dd: case N_div: case N_dl: case N_dt: case N_em: case N_embed: case N_h1: case N_h2: case N_h3: case N_h4:
    case N_h5: case N_h6: case N_head: case N_hr: case N_i: case N_img: case N_li: case N_listing: case N_menu: case N_meta: case N_nobr: case N_ol: case N_p: case N_pre: case N_ruby: case N_s: case N_small:
    case N_span: case N_strong: case N_strike: case N_sub: case N_sup: case N_table: case N_tt: case N_u: case N_ul: case N_var: return 1;
    }
    return 0;
}
static void start_tag(Parser *ps)
{
    int n = ps->t.name;
    if (ps->nopen > 1 && cur(ps)->ns && cur(ps)->name != N_foreignobject) {
        if (!foreign_breakout(ps)) { Node *e = make(ps, 1); if (ps->t.self) put(ps, e); else { insert_elem(ps, e); if (n == N_style || n == N_script) start_raw(ps, n); } return; }
        while (ps->nopen > 1 && cur(ps)->ns) pop(ps);
    }
    if (ps->stage < 4 && !in_tmpl(ps)) {
        if (n == N_html) { need_html(ps); Node *h = ps->open[0]; for (int i = 0; i < ps->t.nat; i++) if (!attr(h, ps->t.at[i].name)) attr_set(h, ps->t.at[i].name, ps->t.at[i].val); return; }
        if (n == N_head) { need_html(ps); if (ps->stage < 2) { ps->head = insert_elem(ps, make(ps, 0)); ps->stage = 2; } return; }
        switch (n) {
        case N_base: case N_basefont: case N_bgsound: case N_link: case N_meta: case N_title: case N_noscript: case N_noframes: case N_style: case N_script: case N_template:
            need_head(ps);
            if (ps->stage == 3 && ps->head && ps->nopen < MAX_OPEN) ps->open[ps->nopen++] = ps->head;     /* after </head>: still into the head */
            if (n == N_noscript && !ps->p->scripts_on) { insert_elem(ps, make(ps, 0)); return; }
            body_start(ps);
            if (ps->stage == 3 && ps->nopen > 1 && cur(ps) == ps->head) pop(ps);
            return;
        }
        if (ps->stage == 2 && is_html(cur(ps), N_noscript)) pop(ps);
        if (n == N_body || n == N_frameset) { need_head(ps); ps->nopen = 1; if (n == N_frameset) ps->t.name = N_body; ps->body = insert_elem(ps, make(ps, 0)); ps->stage = 4; ps->frameset_ok = n == N_body; return; }
        need_body(ps);
    }
    if (ps->stage == 5) ps->stage = 4;
    int c = table_ctx(ps);
    if (c == N_select) { in_select_start(ps); return; }
    if (!c) { body_start(ps); return; }
    int sect = n == N_tbody || n == N_thead || n == N_tfoot, cell = n == N_td || n == N_th, part = sect || n == N_caption || n == N_col || n == N_colgroup;
    if (c == N_caption) { if (part || cell || n == N_tr) { implied_ends(ps, 0); if (!in_scope(ps, N_caption, SC_TABLE)) return; pop_until(ps, N_caption); fmt_clear(ps); start_tag(ps); } else body_start(ps); return; }
    if (c == N_td) { if (part || cell || n == N_tr) { close_cell(ps); start_tag(ps); } else body_start(ps); return; }
    if (c == N_colgroup) {
        if (n == N_col) { put(ps, make(ps, 0)); return; }
        if (n == N_template) { body_start(ps); return; }
        if (!is_html(cur(ps), N_colgroup)) { if (cur(ps)->type == ND_FRAG) return; body_start(ps); return; }
        pop(ps); start_tag(ps); return;
    }
    if (c == N_tr) {
        if (cell) { clear_to(ps, 2); insert_elem(ps, make(ps, 0)); fmt_marker(ps); return; }
        if (part || n == N_tr) { if (!in_scope(ps, N_tr, SC_TABLE)) return; clear_to(ps, 2); pop(ps); start_tag(ps); return; }
    } else if (c == N_tbody || c == N_thead || c == N_tfoot) {
        if (n == N_tr) { clear_to(ps, 1); insert_elem(ps, make(ps, 0)); return; }
        if (cell) { clear_to(ps, 1); insert_name(ps, N_tr); start_tag(ps); return; }
        if (part) { if (!in_scope(ps, N_tbody, SC_TABLE) && !in_scope(ps, N_thead, SC_TABLE) && !in_scope(ps, N_tfoot, SC_TABLE)) return; clear_to(ps, 1); pop(ps); start_tag(ps); return; }
    } else {
        if (n == N_caption) { clear_to(ps, 0); fmt_marker(ps); insert_elem(ps, make(ps, 0)); return; }
        if (n == N_colgroup || sect) { clear_to(ps, 0); insert_elem(ps, make(ps, 0)); return; }
        if (n == N_col) { clear_to(ps, 0); insert_name(ps, N_colgroup); put(ps, make(ps, 0)); return; }
        if (cell || n == N_tr) { clear_to(ps, 0); insert_name(ps, N_tbody); start_tag(ps); return; }
    }
    if (n == N_table) { if (!in_scope(ps, N_table, SC_TABLE)) return; pop_until(ps, N_table); start_tag(ps); return; }
    if (n == N_style || n == N_script || n == N_template) { body_start(ps); return; }
    if (n == N_input) { for (int i = 0; i < ps->t.nat; i++) if (ps->t.at[i].name == N_type && ieq(ps->t.at[i].val, "hidden")) { put(ps, make(ps, 0)); return; } }
    if (n == N_form) { if (!ps->form) { ps->form = make(ps, 0); put(ps, ps->form); } return; }
    ps->foster = 1; body_start(ps); ps->foster = 0;
}
static void end_tag(Parser *ps)
{
    int n = ps->t.name;
    if (ps->nopen > 1 && cur(ps)->ns) {
        for (int i = ps->nopen - 1; i > 0 && ps->open[i]->ns; i--) if (ps->open[i]->name == n) { ps->nopen = i; return; }
        if (n != N_p && n != N_br) { int i = ps->nopen - 1; while (i > 0 && ps->open[i]->ns) i--; if (i <= 0 || (n != ps->open[i]->name && n != N_table && n != N_td && n != N_tr && n != N_div)) return; }
        while (ps->nopen > 1 && cur(ps)->ns) pop(ps);
    }
    if (n == N_script || n == N_style || n == N_title || n == N_noframes || n == N_iframe || n == N_noembed || n == N_textarea || n == N_xmp || (n == N_noscript && ps->p->scripts_on)) {
        if (ps->nopen > 1 && is_html(cur(ps), n)) { Node *s = cur(ps); pop(ps); if (ps->stage == 3 && cur(ps) == ps->head) pop(ps); if (n == N_script) end_script(ps, s); }
        return;
    }
    if (ps->stage < 4) {
        if (n == N_head) { need_head(ps); if (ps->stage == 2) { ps->nopen = 1; ps->stage = 3; } return; }
        if (n == N_noscript || n == N_template) { if (ps->nopen > 1 && is_html(cur(ps), n)) { pop(ps); if (n == N_template) fmt_clear(ps); } else if (n == N_template && in_scope(ps, n, SC_TABLE)) { pop_until(ps, n); fmt_clear(ps); } if (ps->stage == 3 && ps->nopen > 1 && cur(ps) == ps->head) pop(ps); return; }
        if (ps->nopen > 2) { for (int i = ps->nopen - 1; i > 1; i--) if (is_html(ps->open[i], n)) { ps->nopen = i; return; } return; }      /* inside of a template in the head */
        if (n != N_body && n != N_html && n != N_br && n != N_p) return;
        need_body(ps);
    }
    int c = table_ctx(ps);
    if (c == N_select) {
        if (n == N_optgroup) { if (is_html(cur(ps), N_option) && ps->nopen > 2 && is_html(ps->open[ps->nopen - 2], N_optgroup)) pop(ps); if (is_html(cur(ps), N_optgroup)) pop(ps); return; }
        if (n == N_option) { if (is_html(cur(ps), N_option)) pop(ps); return; }
        if (n == N_select) { pop_until(ps, N_select); return; }
        if (n == N_table || n == N_tr || n == N_td || n == N_th || n == N_tbody) { pop_until(ps, N_select); end_tag(ps); }
        return;
    }
    if (c && c != N_td && c != N_caption) {
        if (n == N_table) { if (in_scope(ps, N_table, SC_TABLE)) pop_until(ps, N_table); return; }
        if (n == N_tbody || n == N_thead || n == N_tfoot) { if (in_scope(ps, n, SC_TABLE)) { pop_until(ps, n); } return; }
        if (n == N_tr) { if (in_scope(ps, N_tr, SC_TABLE)) pop_until(ps, N_tr); return; }
        if (n == N_colgroup) { if (is_html(cur(ps), N_colgroup)) pop(ps); return; }
        if (n == N_td || n == N_th || n == N_caption || n == N_col || n == N_body || n == N_html) return;
    }
    if (c == N_td || c == N_caption) {
        if (n == N_td || n == N_th) { if (c == N_td && in_scope(ps, n, SC_TABLE)) { implied_ends(ps, 0); pop_until(ps, n); fmt_clear(ps); } return; }
        if (n == N_caption) { if (c == N_caption) { implied_ends(ps, 0); pop_until(ps, n); fmt_clear(ps); } return; }
        if (n == N_table || n == N_tbody || n == N_thead || n == N_tfoot || n == N_tr) { if (!in_scope(ps, n, SC_TABLE)) return; if (c == N_td) close_cell(ps); else { pop_until(ps, N_caption); fmt_clear(ps); } end_tag(ps); return; }
        if (n == N_body || n == N_html || n == N_col || n == N_colgroup) return;
    }
    switch (n) {
    case N_body: case N_html: if (ps->stage == 4) ps->stage = 5; return;
    case N_template: if (in_scope(ps, n, SC_TABLE) || (ps->nopen > 1 && is_html(cur(ps), n))) { pop_until(ps, n); fmt_clear(ps); } else for (int i = ps->nopen - 1; i > 0; i--) if (is_html(ps->open[i], N_template)) { ps->nopen = i; fmt_clear(ps); break; } return;
    case N_address: case N_article: case N_aside: case N_blockquote: case N_button: case N_center: case N_details: case N_dialog: case N_dir: case N_div: case N_dl: case N_fieldset: case N_figcaption:
    case N_figure: case N_footer: case N_header: case N_hgroup: case N_listing: case N_main: case N_menu: case N_nav: case N_ol: case N_pre: case N_search: case N_section: case N_summary: case N_ul:
        if (in_scope(ps, n, SC_DEFAULT)) { implied_ends(ps, 0); pop_until(ps, n); }
        return;
    case N_form: {
        Node *f = ps->form;
        if (ps->ctx) { if (in_scope(ps, n, SC_DEFAULT)) { implied_ends(ps, 0); pop_until(ps, n); } return; }
        ps->form = NULL;
        if (!f || !in_scope(ps, n, SC_DEFAULT)) return;
        implied_ends(ps, 0);
        int i = open_index(ps, f);
        if (i > 0) open_drop(ps, i);
        return;
    }
    case N_p: if (!in_scope(ps, N_p, SC_BUTTON)) insert_name(ps, N_p); implied_ends(ps, N_p); pop_until(ps, N_p); return;
    case N_li: if (in_scope(ps, n, SC_LIST)) { implied_ends(ps, n); pop_until(ps, n); } return;
    case N_dd: case N_dt: if (in_scope(ps, n, SC_DEFAULT)) { implied_ends(ps, n); pop_until(ps, n); } return;
    case N_h1: case N_h2: case N_h3: case N_h4: case N_h5: case N_h6: if (in_scope(ps, N_h1, SC_DEFAULT)) { implied_ends(ps, 0); pop_until(ps, N_h1); } return;
    case N_applet: case N_marquee: case N_object: if (in_scope(ps, n, SC_DEFAULT)) { implied_ends(ps, 0); pop_until(ps, n); fmt_clear(ps); } return;
    case N_br: reconstruct(ps); { Node *b = node_new(ps->p, ND_ELEM, N_br); put(ps, b); } return;
    }
    if (is_format(n)) { adoption(ps, n); return; }
    other_end(ps, n);
}
static void text_token(Parser *ps)
{
    char *s = ps->t.s;
    int n = ps->t.n;
    if (ps->nopen > 0 && ps->nopen <= MAX_OPEN) {            /* the content of a raw text element */
        Node *c = cur(ps);
        if (c->type == ND_ELEM && !c->ns) switch (c->name) { case N_script: case N_style: case N_title: case N_textarea: case N_xmp: case N_iframe: case N_noembed: case N_noframes: insert_text(ps, s, n); return; case N_noscript: if (ps->p->scripts_on) { insert_text(ps, s, n); return; } }
        if (c->type == ND_ELEM && c->ns) { insert_text(ps, s, n); return; }
    }
    int lead = 0;
    while (lead < n && is_ws((u8)s[lead])) lead++;
    if (ps->stage < 4 && !(ps->nopen > 2)) {                 /* white space between the head's elements stays there, text opens the body */
        if (ps->stage == 2 && lead) insert_text(ps, s, lead);
        s += lead; n -= lead;
        if (!n) return;
        if (ps->stage == 2 && ps->nopen > 1 && is_html(cur(ps), N_noscript)) pop(ps);
        need_body(ps);
        lead = 0;
    }
    int c = table_ctx(ps);
    if (c && c != N_td && c != N_caption && c != N_select && (is_tablish(cur(ps)) || is_html(cur(ps), N_colgroup))) {
        if (lead == n) { if (!is_html(cur(ps), N_colgroup)) insert_text(ps, s, n); return; }
        if (is_html(cur(ps), N_colgroup)) pop(ps);
        ps->foster = 1; reconstruct(ps); insert_text(ps, s, n); ps->foster = 0;
        return;
    }
    if (lead < n && ps->stage == 5) ps->stage = 4;
    if (c != N_select) reconstruct(ps);
    insert_text(ps, s, n);
}
static void doctype(Parser *ps)
{
    Page *p = ps->p;
    if (ps->ctx || ps->stage > 0 || doc_elem(p)) return;
    const char *s = ps->t.s + 7;
    while (is_ws((u8)*s)) s++;
    int k = 0;
    char nm[32];
    while (s[k] && !is_ws((u8)s[k]) && k < 31) { nm[k] = (char)lower((u8)s[k]); k++; }
    Node *d = node_new(p, ND_DOCTYPE, name_of(&p->names, nm, k));
    node_append(ps->root, d);
    int legacy = istrstr(s, "transitional") || istrstr(s, "html 3") || istrstr(s, "html 2") || istrstr(s, "frameset");
    p->quirks = !(k == 4 && !memcmp(nm, "html", 4)) || (legacy && !istrstr(s, "http://") && !istrstr(s, "xhtml"));
}
Node *parser_run(Parser *ps, int eof)
{
    if (ps->done) return NULL;
    if (!ps->ctx && ps->pos == 0 && !ps->nopen) ps->p->quirks = 1;
    while (next_token(ps)) {
        switch (ps->t.k) {
        case G_DOCTYPE: doctype(ps); break;
        case G_COMMENT: {
            Node *c = node_new(ps->p, ND_COMMENT, 0);
            c->text = wdupn(ps->m, ps->t.s, ps->t.n); c->len = ps->t.n;
            if (ps->nopen) node_append(cur(ps)->tmpl ? cur(ps)->tmpl : cur(ps), c); else node_append(ps->root, c);
            break;
        }
        case G_TEXT: text_token(ps); break;
        case G_START: start_tag(ps); break;
        case G_END: end_tag(ps); break;
        }
        if (ps->wait) { Node *s = ps->wait; ps->wait = NULL; return s; }
        if (ps->pos > 1 << 20 && ps->pos > ps->in.n / 2 && !ps->ctx) { memmove(ps->in.p, ps->in.p + ps->pos, (size_t)(ps->in.n - ps->pos)); ps->in.n -= ps->pos; ps->pos = 0; }
    }
    if (!eof) return NULL;
    if (!ps->ctx) need_body(ps);
    ps->done = 1;
    tok_free(ps);
    return NULL;
}
void html_fragment(Page *p, Node *into, Node *ctx, const char *s, int n)
{
    Parser *ps = parser_new(p, ctx);
    parser_feed(ps, s, n);
    parser_run(ps, 1);
    Node *f = ps->root;
    parser_free(ps);
    for (Node *c; (c = f->first); ) { if (node_depth_ok(into, c)) node_append(into, c); else node_free_tree(c); }
    node_free_tree(f);
}
