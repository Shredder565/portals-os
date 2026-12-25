/*
 * jsre.c - regular expressions of JavaScript: a parser, a small byte code and
 * a backtracking matcher with its own stack (no recursion on the text) that
 * asks js_poll now and then, so that no pattern can hang the page. Flags
 * d g i m s u y; groups, named groups, back references, lookahead and
 * lookbehind, lazy quantifiers; \p{...} knows only the coarse classes.
 */
#include "js.h"

enum { N_CHAR_, N_ANY_, N_CLASS_, N_SEQ_, N_ALT_, N_GROUP_, N_REP_, N_BOL_, N_EOL_, N_WB_, N_NWB_, N_REF_, N_LOOK_, N_EMPTY_, N_NREF_ };
typedef struct RN { u8 t, neg, back, lazy; int c, a, b; struct RN *l, *r; char *name; } RN;       /* c: the character or class; a, b: repetition, groups inside */
typedef struct { u32 *r; int n, cap; u8 neg; } Cset;
struct Regex { int *code; int n, cap; Cset *cls; int ncls, capcls; int ncap, nreg, flags; char **names; };
enum { R_CHAR, R_ANY, R_CLASS, R_SPLIT, R_JMP, R_SAVE, R_BOL, R_EOL, R_WB, R_NWB, R_REF, R_LOOK, R_OK, R_MATCH, R_SET0, R_LOOP, R_POS, R_MOVED, R_CLR };
enum { RF_G = 1, RF_I = 2, RF_M = 4, RF_S = 8, RF_U = 16, RF_Y = 32, RF_D = 64 };
typedef struct { RT *rt; Arena a; Regex *re; const u16 *s; int n, at, ngroup, total; const char *err; char *names[256]; int depth; } Rp;

static u32 fold(u32 c)
{
    if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F)) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    if ((c >= 0x100 && c < 0x130) || (c >= 0x132 && c < 0x138) || (c >= 0x14A && c < 0x178) || (c >= 0x1E00 && c < 0x1E95)) return c & ~1u;
    if (c == 0xFF) return 0x178;
    return c;
}
static RN *mk(Rp *p, int t) { RN *n = aa(&p->a, sizeof *n); n->t = (u8)t; return n; }
static RN *err(Rp *p, const char *m) { if (!p->err) p->err = m; return mk(p, N_EMPTY_); }
static int pk(Rp *p, int d) { return p->at + d < p->n ? p->s[p->at + d] : -1; }
static u32 rd(Rp *p) { u32 c = p->s[p->at++]; if (p->re->flags & RF_U && c >= 0xD800 && c < 0xDC00 && p->at < p->n && p->s[p->at] >= 0xDC00 && p->s[p->at] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (p->s[p->at++] - 0xDC00u); return c; }
static void rng(Rp *p, Cset *c, u32 a, u32 b) { GROW(p->rt->m, c->r, c->n + 1, c->cap); c->r[c->n++] = a; c->r[c->n++] = b; }
static int in_set(const Cset *c, u32 v) { for (int i = 0; i < c->n; i += 2) if (v >= c->r[i] && v <= c->r[i + 1]) return 1; return 0; }
static void add_neg(Rp *p, Cset *to, Cset *x)               /* everything that is not in x (whose ranges are sorted) */
{
    u32 at = 0;
    for (int i = 0; i < x->n; i += 2) { if (x->r[i] > at) rng(p, to, at, x->r[i] - 1); at = x->r[i + 1] + 1; }
    rng(p, to, at, 0x10FFFF);
}
static void esc_class(Rp *p, Cset *to, int c)               /* \d \w \s and their opposites */
{
    static const u32 d[] = { '0', '9' }, w[] = { '0', '9', 'A', 'Z', '_', '_', 'a', 'z' }, s[] = { 9, 13, 32, 32, 0xA0, 0xA0, 0x1680, 0x1680, 0x2000, 0x200A, 0x2028, 0x2029, 0x202F, 0x202F, 0x205F, 0x205F, 0x3000, 0x3000, 0xFEFF, 0xFEFF };
    int l = c | 32;
    const u32 *t = l == 'd' ? d : l == 'w' ? w : s;
    Cset x = { (u32 *)(uintptr_t)t, l == 'd' ? 2 : l == 'w' ? 8 : COUNT(s), 0, 0 };
    if (c != l) add_neg(p, to, &x); else for (int i = 0; i < x.n; i += 2) rng(p, to, t[i], t[i + 1]);
}
static void prop_class(Rp *p, Cset *to, int neg)            /* \p{...}: coarse */
{
    static const u32 lu[] = { 'A', 'Z', 0xC0, 0xD6, 0xD8, 0xDE, 0x391, 0x3A9, 0x410, 0x42F }, ll[] = { 'a', 'z', 0xB5, 0xB5, 0xDF, 0xF6, 0xF8, 0xFF, 0x3B1, 0x3C9, 0x430, 0x45F },
        le[] = { 'A', 'Z', 'a', 'z', 0xAA, 0xAA, 0xB5, 0xB5, 0xBA, 0xBA, 0xC0, 0xD6, 0xD8, 0xF6, 0xF8, 0x2C1, 0x370, 0x373, 0x376, 0x377, 0x37B, 0x37D, 0x386, 0x386, 0x388, 0x481, 0x48A, 0x559, 0x561, 0x587, 0x5D0, 0x5F2, 0x620, 0x64A, 0x671, 0x6D3, 0x900, 0x939, 0xE01, 0xE30, 0x10A0, 0x1248, 0x1E00, 0x1FFC, 0x2C00, 0x2DFF, 0x3041, 0x3096, 0x30A1, 0x30FA, 0x3400, 0x9FFF, 0xAC00, 0xD7A3, 0xF900, 0xFAFF, 0x20000, 0x323AF },
        nd[] = { '0', '9', 0xB2, 0xB3, 0xB9, 0xB9, 0xBC, 0xBE, 0x660, 0x669, 0x6F0, 0x6F9, 0x966, 0x96F, 0xFF10, 0xFF19 }, pu[] = { '!', '#', '%', '*', ',', '/', ':', ';', '?', '@', '[', ']', '_', '_', '{', '{', '}', '}', 0xA1, 0xA1, 0xA7, 0xA7, 0xAB, 0xAB, 0xB6, 0xB7, 0xBB, 0xBB, 0xBF, 0xBF, 0x2010, 0x2027, 0x2030, 0x205E, 0x3001, 0x3003, 0x3008, 0x3011 },
        em[] = { 0xA9, 0xA9, 0xAE, 0xAE, 0x203C, 0x203C, 0x2190, 0x21FF, 0x2300, 0x23FF, 0x2600, 0x27BF, 0x2B00, 0x2BFF, 0x1F000, 0x1FAFF }, wsp[] = { 9, 13, 32, 32, 0xA0, 0xA0, 0x2000, 0x200A, 0x3000, 0x3000 };
    char nm[40];
    int k = 0;
    if (pk(p, 0) != '{') { err(p, "Invalid property name"); return; }
    p->at++;
    while (pk(p, 0) >= 0 && pk(p, 0) != '}') { int c = p->s[p->at++]; if (c == '=') k = 0; else if (k < 39) nm[k++] = (char)c; }
    p->at++;
    nm[k] = 0;
    const u32 *t = le;
    int n = COUNT(le);
    if (!strcmp(nm, "Lu") || !strcmp(nm, "Uppercase") || !strcmp(nm, "Uppercase_Letter")) { t = lu; n = COUNT(lu); } else if (!strcmp(nm, "Ll") || !strcmp(nm, "Lowercase") || !strcmp(nm, "Lowercase_Letter")) { t = ll; n = COUNT(ll); }
    else if (nm[0] == 'N') { t = nd; n = COUNT(nd); } else if (nm[0] == 'P') { t = pu; n = COUNT(pu); } else if (nm[0] == 'E') { t = em; n = COUNT(em); } else if (nm[0] == 'S' || nm[0] == 'W') { if (nm[0] == 'S' && strcmp(nm, "Space_Separator")) { t = em; n = COUNT(em); } else { t = wsp; n = COUNT(wsp); } }
    Cset x = { (u32 *)(uintptr_t)t, n, 0, 0 };
    if (neg) add_neg(p, to, &x); else for (int i = 0; i < n; i += 2) rng(p, to, t[i], t[i + 1]);
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static u32 esc_char(Rp *p, int c)                           /* the character of an escape; p->at after c */
{
    switch (c) {
    case 'n': return '\n'; case 't': return '\t'; case 'r': return '\r'; case 'f': return 12; case 'v': return 11;
    case '0': if (!(pk(p, 0) >= '0' && pk(p, 0) <= '9')) return 0; break;
    case 'c': if ((pk(p, 0) | 32) >= 'a' && (pk(p, 0) | 32) <= 'z') return (u32)p->s[p->at++] & 31; return '\\';
    case 'x': if (hexv(pk(p, 0)) >= 0 && hexv(pk(p, 1)) >= 0) { u32 v = (u32)(hexv(pk(p, 0)) * 16 + hexv(pk(p, 1))); p->at += 2; return v; } return 'x';
    case 'u':
        if (pk(p, 0) == '{' && p->re->flags & RF_U) { u32 v = 0; p->at++; while (hexv(pk(p, 0)) >= 0 && v < 0x110000) v = v * 16 + (u32)hexv(p->s[p->at++]); if (pk(p, 0) == '}') p->at++; return v > 0x10FFFF ? 0xFFFD : v; }
        { u32 v = 0; int i = 0; for (; i < 4 && hexv(pk(p, i)) >= 0; i++) v = v * 16 + (u32)hexv(pk(p, i)); if (i < 4) return 'u'; p->at += 4;
          if (p->re->flags & RF_U && v >= 0xD800 && v < 0xDC00 && pk(p, 0) == '\\' && pk(p, 1) == 'u') { u32 w = 0; for (i = 0; i < 4 && hexv(pk(p, 2 + i)) >= 0; i++) w = w * 16 + (u32)hexv(pk(p, 2 + i)); if (i == 4 && w >= 0xDC00 && w < 0xE000) { p->at += 6; v = 0x10000 + ((v - 0xD800) << 10) + (w - 0xDC00); } }
          return v; }
    }
    return (u32)c;
}
static int new_set(Rp *p) { Regex *re = p->re; GROW(p->rt->m, re->cls, re->ncls, re->capcls); memset(&re->cls[re->ncls], 0, sizeof(Cset)); return re->ncls++; }
static RN *klass(Rp *p)                                     /* after '[' */
{
    RN *n = mk(p, N_CLASS_);
    int id = new_set(p);
    n->c = id;
    if (pk(p, 0) == '^') { p->re->cls[id].neg = 1; p->at++; }
    while (pk(p, 0) != ']') {
        if (p->at >= p->n) return err(p, "Unterminated character class");
        u32 a[2];
        int k = 0, is_set = 0;
        for (; k < 2; k++) {
            u32 c = rd(p);
            Cset *to = &p->re->cls[id];
            if (c == '\\') {
                if (p->at >= p->n) return err(p, "\\ at the end of the pattern");
                int e = p->s[p->at++];
                if (strchr("dDwWsS", e < 128 ? e : 1)) { esc_class(p, to, e); is_set = 1; }
                else if ((e == 'p' || e == 'P') && p->re->flags & RF_U) { prop_class(p, to, e == 'P'); is_set = 1; }
                else if (e == 'b') c = 8; else if (e == '-') c = '-'; else c = esc_char(p, e);
            }
            a[k] = c;
            if (is_set) { if (k) { rng(p, &p->re->cls[id], a[0], a[0]); rng(p, &p->re->cls[id], '-', '-'); } break; }
            if (k == 0 && !(pk(p, 0) == '-' && pk(p, 1) != ']' && pk(p, 1) >= 0)) { rng(p, to, c, c); break; }
            if (k == 0) p->at++;
        }
        if (k == 2 && !is_set) { if (a[0] > a[1]) return err(p, "Range out of order in character class"); rng(p, &p->re->cls[id], a[0], a[1]); }
    }
    p->at++;
    return n;
}
static RN *alt(Rp *p);
static RN *atom(Rp *p, int *quant)
{
    u32 c = rd(p);
    RN *n;
    *quant = 1;
    switch (c) {
    case '.': return mk(p, N_ANY_);
    case '^': *quant = 0; return mk(p, N_BOL_);
    case '$': *quant = 0; return mk(p, N_EOL_);
    case '[': return klass(p);
    case '(': {
        n = mk(p, N_GROUP_);
        int first = p->ngroup, look = 0;
        if (pk(p, 0) == '?') {
            p->at++;
            int k = pk(p, 0);
            if (k == ':') { p->at++; n->a = -1; }
            else if (k == '=' || k == '!') { p->at++; look = 1; n->neg = k == '!'; }
            else if (k == '<' && (pk(p, 1) == '=' || pk(p, 1) == '!')) { n->neg = pk(p, 1) == '!'; n->back = 1; p->at += 2; look = 1; }
            else if (k == '<') {
                char nm[64];
                int q = 0;
                p->at++;
                while (pk(p, 0) >= 0 && pk(p, 0) != '>') { int ch = p->s[p->at++]; if (q < 60) nm[q++] = ch < 128 ? (char)ch : '_'; }
                if (pk(p, 0) != '>' || !q) return err(p, "Invalid capture group name");
                p->at++;
                nm[q] = 0;
                if (p->ngroup < 255) p->names[p->ngroup + 1] = astr(&p->a, nm, q);
            } else return err(p, "Invalid group");
        }
        if (look) { n->t = N_LOOK_; n->a = -1; *quant = n->back ? 0 : 1; }
        else if (n->a != -1) { if (p->ngroup >= 254) return err(p, "Too many groups"); n->a = ++p->ngroup; }
        if (++p->depth > 200 || !stack_ok(p->rt->m)) return err(p, "The pattern is nested too deeply");
        n->l = alt(p);
        p->depth--;
        if (pk(p, 0) != ')') return err(p, "Unterminated group");
        p->at++;
        n->b = first;
        return n;
    }
    case ')': return err(p, "Unmatched ')'");
    case '*': case '+': case '?': return err(p, "Nothing to repeat");
    case '\\': {
        if (p->at >= p->n) return err(p, "\\ at the end of the pattern");
        int e = p->s[p->at++];
        if (e == 'b' || e == 'B') { *quant = 0; return mk(p, e == 'b' ? N_WB_ : N_NWB_); }
        if (strchr("dDwWsS", e < 128 ? e : 1)) { n = mk(p, N_CLASS_); n->c = new_set(p); esc_class(p, &p->re->cls[n->c], e); return n; }
        if ((e == 'p' || e == 'P') && p->re->flags & RF_U) { n = mk(p, N_CLASS_); n->c = new_set(p); prop_class(p, &p->re->cls[n->c], e == 'P'); return n; }
        if (e >= '1' && e <= '9') {
            int v = e - '0', at = p->at;
            while (pk(p, 0) >= '0' && pk(p, 0) <= '9' && v < 1000) v = v * 10 + p->s[p->at++] - '0';
            if (v <= p->total) { n = mk(p, N_REF_); n->a = v; return n; }
            p->at = at;
            n = mk(p, N_CHAR_); n->c = e < '8' ? e - '0' : e;
            return n;
        }
        if (e == 'k' && pk(p, 0) == '<') { int b = ++p->at; while (pk(p, 0) >= 0 && pk(p, 0) != '>') p->at++; n = mk(p, N_NREF_); n->name = aa(&p->a, (size_t)(p->at - b) + 1); for (int i = b; i < p->at; i++) n->name[i - b] = p->s[i] < 128 ? (char)p->s[i] : '_'; p->at++; return n; }
        n = mk(p, N_CHAR_); n->c = (int)esc_char(p, e);
        return n;
    }
    }
    n = mk(p, N_CHAR_); n->c = (int)c;
    return n;
}
static RN *seq(Rp *p)
{
    RN *first = NULL, **at = &first;
    while (p->at < p->n && pk(p, 0) != '|' && pk(p, 0) != ')' && !p->err) {
        int q, lo = -1, hi = -1, g0 = p->ngroup;
        RN *a = atom(p, &q);
        int c = pk(p, 0), save = p->at;
        if (c == '*') { lo = 0; p->at++; } else if (c == '+') { lo = 1; p->at++; } else if (c == '?') { lo = 0; hi = 1; p->at++; }
        else if (c == '{') {
            int v = 0, any = 0;
            p->at++;
            while (pk(p, 0) >= '0' && pk(p, 0) <= '9') { if (v < 1000000) v = v * 10 + p->s[p->at] - '0'; p->at++; any = 1; }
            if (any) { lo = hi = v; if (pk(p, 0) == ',') { p->at++; hi = -1; v = 0; any = 0; while (pk(p, 0) >= '0' && pk(p, 0) <= '9') { if (v < 1000000) v = v * 10 + p->s[p->at] - '0'; p->at++; any = 1; } if (any) hi = v; } }
            if (lo < 0 || pk(p, 0) != '}') { lo = -1; p->at = save; if (q == 2) return err(p, "Bad quantifier"); RN *w = mk(p, N_SEQ_); w->l = a; *at = w; at = &w->r; w = mk(p, N_SEQ_); w->l = mk(p, N_CHAR_); w->l->c = '{'; p->at++; *at = w; at = &w->r; continue; }
            p->at++;
            if (hi >= 0 && hi < lo) return err(p, "numbers out of order in {} quantifier");
        }
        if (lo >= 0) { if (!q) return err(p, "Nothing to repeat"); RN *r = mk(p, N_REP_); r->a = lo; r->b = hi; r->l = a; r->c = g0 << 16 | p->ngroup; if (pk(p, 0) == '?') { r->lazy = 1; p->at++; } a = r; }
        RN *w = mk(p, N_SEQ_);
        w->l = a; *at = w; at = &w->r;
    }
    return first ? first : mk(p, N_EMPTY_);
}
static RN *alt(Rp *p)
{
    RN *l = seq(p);
    while (pk(p, 0) == '|' && !p->err) { p->at++; RN *n = mk(p, N_ALT_); n->l = l; n->r = seq(p); l = n; }
    return l;
}
/* ---- code ---- */
static int em(Rp *p, int v) { Regex *re = p->re; if (re->n > 200000) { err(p, "The pattern is too large"); return 0; } GROW(p->rt->m, re->code, re->n, re->cap); re->code[re->n] = v; return re->n++; }
static void gen(Rp *p, RN *n, int back)
{
    Regex *re = p->re;
    if (!n || p->err) return;
    if (!stack_ok(p->rt->m)) { err(p, "The pattern is nested too deeply"); return; }
    switch (n->t) {
    case N_EMPTY_: return;
    case N_CHAR_: em(p, R_CHAR); em(p, re->flags & RF_I ? (int)fold((u32)n->c) : n->c); em(p, back); return;
    case N_ANY_: em(p, R_ANY); em(p, 0); em(p, back); return;
    case N_CLASS_: em(p, R_CLASS); em(p, n->c); em(p, back); return;
    case N_SEQ_:
        if (back) { RN *v[2000]; int k = 0; for (; n && n->t == N_SEQ_ && k < 2000; n = n->r) v[k++] = n->l; if (n) { err(p, "The pattern is too large"); return; } while (k) gen(p, v[--k], back); return; }
        for (; n && n->t == N_SEQ_; n = n->r) gen(p, n->l, back);
        return;
    case N_ALT_: { em(p, R_SPLIT); int a = em(p, 0), b = em(p, 0); re->code[a] = re->n; gen(p, n->l, back); em(p, R_JMP); int j = em(p, 0); if (p->err) return; re->code[b] = re->n; gen(p, n->r, back); re->code[j] = re->n; return; }
    case N_GROUP_: if (n->a < 0) { gen(p, n->l, back); return; } em(p, R_SAVE); em(p, 2 * n->a + (back ? 1 : 0)); gen(p, n->l, back); em(p, R_SAVE); em(p, 2 * n->a + (back ? 0 : 1)); return;
    case N_LOOK_: { em(p, R_LOOK); int e = em(p, 0); em(p, n->neg); gen(p, n->l, n->back); em(p, R_OK); if (p->err) return; re->code[e] = re->n; return; }
    case N_BOL_: em(p, R_BOL); return; case N_EOL_: em(p, R_EOL); return; case N_WB_: em(p, R_WB); return; case N_NWB_: em(p, R_NWB); return;
    case N_NREF_: for (int i = 1; i <= p->ngroup && i < 256; i++) if (p->names[i] && !strcmp(p->names[i], n->name)) n->a = i; if (!n->a) return;   /* fall through */
    case N_REF_: em(p, R_REF); em(p, n->a); em(p, back); return;
    case N_REP_: {
        int g0 = (n->c >> 16) + 1, g1 = n->c & 0xFFFF, simple = n->l->t == N_CHAR_ || n->l->t == N_ANY_ || n->l->t == N_CLASS_;
        if (n->b == 0) return;
        if (n->a == 0 && n->b == 1) { em(p, R_SPLIT); int a = em(p, 0), b = em(p, 0); re->code[n->lazy ? b : a] = re->n; if (g1 >= g0) { em(p, R_CLR); em(p, g0); em(p, g1); } gen(p, n->l, back); if (p->err) return; re->code[n->lazy ? a : b] = re->n; return; }
        if (simple && n->a <= 1 && n->b < 0) {             /* x* x+: without counters */
            if (n->a) gen(p, n->l, back);
            int top = em(p, R_SPLIT), a = em(p, 0), b = em(p, 0);
            re->code[n->lazy ? b : a] = re->n; gen(p, n->l, back); em(p, R_JMP); em(p, top); if (p->err) return; re->code[n->lazy ? a : b] = re->n;
            return;
        }
        int r = re->nreg;
        re->nreg += 2;                                     /* a counter and a place */
        if (re->nreg > 2000) { err(p, "The pattern is too large"); return; }
        em(p, R_SET0); em(p, r);
        int top = em(p, R_LOOP);                           /* LOOP r min max lazy end */
        em(p, r); em(p, n->a); em(p, n->b); em(p, n->lazy); int e = em(p, 0);
        em(p, R_POS); em(p, r + 1);
        if (g1 >= g0) { em(p, R_CLR); em(p, g0); em(p, g1); }
        gen(p, n->l, back);
        em(p, R_MOVED); em(p, r + 1); em(p, r); em(p, n->a);
        em(p, R_JMP); em(p, top);
        if (p->err) return;
        re->code[e] = re->n;
        return;
    }
    }
}
Regex *re_compile(RT *rt, const u16 *src, int n, const char *flags, const char **er)
{
    Regex *re = wa(rt->m, sizeof *re);
    *er = NULL;
    for (const char *f = flags; *f; f++) { int b = *f == 'g' ? RF_G : *f == 'i' ? RF_I : *f == 'm' ? RF_M : *f == 's' ? RF_S : *f == 'u' || *f == 'v' ? RF_U : *f == 'y' ? RF_Y : *f == 'd' ? RF_D : 0; if (!b || re->flags & b) { *er = "Invalid flags"; re_free(rt, re); return NULL; } re->flags |= b; }
    Rp p;
    memset(&p, 0, sizeof p);
    p.rt = rt; p.a.m = rt->m; p.re = re; p.s = src; p.n = n;
    for (int i = 0, in = 0; i < n; i++) { if (src[i] == '\\') i++; else if (src[i] == '[') in = 1; else if (src[i] == ']') in = 0; else if (src[i] == '(' && !in && (i + 1 >= n || src[i + 1] != '?' || (i + 3 < n && src[i + 2] == '<' && src[i + 3] != '=' && src[i + 3] != '!'))) p.total++; }
    RN *t = alt(&p);
    if (!p.err && p.at < n) err(&p, "Unmatched ')'");
    re->ncap = p.ngroup + 1;
    if (!p.err) { em(&p, R_SAVE); em(&p, 0); gen(&p, t, 0); em(&p, R_SAVE); em(&p, 1); em(&p, R_MATCH); }
    if (!p.err) for (int i = 1; i <= p.ngroup && i < 256; i++) if (p.names[i]) { if (!re->names) re->names = wan(rt->m, (size_t)re->ncap, sizeof(char *)); re->names[i] = wdup(rt->m, p.names[i]); }
    *er = p.err;
    arena_free(&p.a);
    if (*er) { re_free(rt, re); return NULL; }
    return re;
}
void re_free(RT *rt, Regex *re)
{
    if (!re) return;
    for (int i = 0; i < re->ncls; i++) wf(rt->m, re->cls[i].r);
    if (re->names) { for (int i = 0; i < re->ncap; i++) wf(rt->m, re->names[i]); wf(rt->m, re->names); }
    wf(rt->m, re->cls); wf(rt->m, re->code); wf(rt->m, re);
}
int re_ncap(Regex *re) { return re->ncap; }
const char *re_group_name(Regex *re, int i) { return re->names && i < re->ncap ? re->names[i] : NULL; }
int re_flag(Regex *re, int c) { return re->flags & (c == 'g' ? RF_G : c == 'i' ? RF_I : c == 'm' ? RF_M : c == 's' ? RF_S : c == 'u' ? RF_U : c == 'y' ? RF_Y : RF_D); }

/* ---- matching: a stack of what to try next and of what to undo ---- */
typedef struct { RT *rt; Regex *re; const u16 *s; int n; int *cap; int *reg; int *st; int sp, scap; int steps; } M;
static void push3(M *m, int a, int b, int c) { if (m->sp + 3 > m->scap) { m->scap = m->scap ? m->scap * 2 : 1024; if (m->scap > 60000000) mem_die(m->rt->m); m->st = wr(m->rt->m, m->st, (size_t)m->scap * sizeof(int)); } m->st[m->sp++] = a; m->st[m->sp++] = b; m->st[m->sp++] = c; }
#define UNDO_CAP (-1)
#define UNDO_REG (-2)
static void set_cap(M *m, int i, int v) { push3(m, UNDO_CAP, i, m->cap[i]); m->cap[i] = v; }
static void set_reg(M *m, int i, int v) { push3(m, UNDO_REG, i, m->reg[i]); m->reg[i] = v; }
static int word(const u16 *s, int n, int i) { if (i < 0 || i >= n) return 0; int c = s[i]; return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '_'; }
static int nl(int c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }
static int go(M *m, int pc, int at)                         /* 1: matched (the captures are set), 0: no, -1: stopped */
{
    const int *code = m->re->code;
    const u16 *s = m->s;
    int n = m->n, base = m->sp, fl = m->re->flags;
    if (!stack_ok(m->rt->m)) return -1;
    for (;;) {
        if (++m->steps > 100000) { m->steps = 0; if (js_poll(m->rt)) return -1; }
        switch (code[pc]) {
        case R_CHAR: case R_ANY: case R_CLASS: {
            int back = code[pc + 2], i = back ? at - 1 : at, w = 1;
            if (i < 0 || i >= n) goto fail;
            u32 c = s[i];
            if (fl & RF_U) { if (!back && c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00u); w = 2; } else if (back && c >= 0xDC00 && c < 0xE000 && i > 0 && s[i - 1] >= 0xD800 && s[i - 1] < 0xDC00) { c = 0x10000 + ((s[i - 1] - 0xD800u) << 10) + (c - 0xDC00); w = 2; } }
            if (code[pc] == R_CHAR) { if ((fl & RF_I ? fold(c) : c) != (u32)code[pc + 1]) goto fail; }
            else if (code[pc] == R_ANY) { if (!(fl & RF_S) && nl((int)c)) goto fail; }
            else { const Cset *k = &m->re->cls[code[pc + 1]]; int in = in_set(k, c); if (!in && fl & RF_I) { u32 f = fold(c); in = in_set(k, f) || (f < 0x590 && (in_set(k, f + 32) && fold(f + 32) == f)); } if (in == k->neg) goto fail; }
            at += back ? -w : w;
            pc += 3;
            break;
        }
        case R_SPLIT: push3(m, code[pc + 2], at, 0); pc = code[pc + 1]; break;
        case R_JMP: pc = code[pc + 1]; break;
        case R_SAVE: set_cap(m, code[pc + 1], at); pc += 2; break;
        case R_BOL: if (at && !(fl & RF_M && nl(s[at - 1]))) goto fail; pc++; break;
        case R_EOL: if (at < n && !(fl & RF_M && nl(s[at]))) goto fail; pc++; break;
        case R_WB: case R_NWB: if ((word(s, n, at - 1) != word(s, n, at)) != (code[pc] == R_WB)) goto fail; pc++; break;
        case R_REF: {
            int a = m->cap[2 * code[pc + 1]], z = m->cap[2 * code[pc + 1] + 1], back = code[pc + 2];
            if (a >= 0 && z >= a) {
                int l = z - a, b = back ? at - l : at;
                if (b < 0 || b + l > n) goto fail;
                for (int i = 0; i < l; i++) if (s[a + i] != s[b + i] && !(fl & RF_I && fold(s[a + i]) == fold(s[b + i]))) goto fail;
                at = back ? b : b + l;
            }
            pc += 3;
            break;
        }
        case R_LOOK: {
            int sp0 = m->sp, r = go(m, pc + 3, at);
            if (r < 0) return -1;
            if (r != !code[pc + 2]) { while (m->sp > sp0) { m->sp -= 3; int *e = m->st + m->sp; if (e[0] == UNDO_CAP) m->cap[e[1]] = e[2]; else if (e[0] == UNDO_REG) m->reg[e[1]] = e[2]; } goto fail; }
            int w = sp0;                                   /* its choices are over, but what it captured can still be undone */
            for (int i = sp0; i < m->sp; i += 3) if (m->st[i] < 0) { m->st[w] = m->st[i]; m->st[w + 1] = m->st[i + 1]; m->st[w + 2] = m->st[i + 2]; w += 3; }
            m->sp = w;
            pc = code[pc + 1];
            break;
        }
        case R_OK: case R_MATCH: return 1;
        case R_SET0: set_reg(m, code[pc + 1], 0); pc += 2; break;
        case R_LOOP: {
            int r = code[pc + 1], c = m->reg[r], lo = code[pc + 2], hi = code[pc + 3], lazy = code[pc + 4], end = code[pc + 5];
            if (c < lo) { set_reg(m, r, c + 1); pc += 6; break; }
            if (hi >= 0 && c >= hi) { pc = end; break; }
            if (lazy) { push3(m, -3 - pc, at, c); pc = end; break; }        /* later: one more round */
            push3(m, end, at, 0);
            set_reg(m, r, c + 1); pc += 6;
            break;
        }
        case R_POS: set_reg(m, code[pc + 1], at); pc += 2; break;
        case R_MOVED: if (m->reg[code[pc + 1]] == at && m->reg[code[pc + 2]] > code[pc + 3]) goto fail; pc += 4; break;      /* an empty round leads nowhere */
        case R_CLR: for (int i = 2 * code[pc + 1]; i < 2 * code[pc + 2] + 2; i++) if (m->cap[i] >= 0) set_cap(m, i, -1); pc += 3; break;
        default: return 0;
        }
        continue;
    fail:
        for (;;) {
            if (m->sp <= base) return 0;
            m->sp -= 3;
            int *e = m->st + m->sp;
            if (e[0] == UNDO_CAP) m->cap[e[1]] = e[2];
            else if (e[0] == UNDO_REG) m->reg[e[1]] = e[2];
            else if (e[0] <= -3) { pc = -3 - e[0]; at = e[1]; int c = e[2]; set_reg(m, code[pc + 1], c + 1); pc += 6; break; }
            else { pc = e[0]; at = e[1]; break; }
        }
    }
}
int re_exec(RT *rt, Regex *re, const u16 *s, int n, int at, int *caps)
{
    M m;
    memset(&m, 0, sizeof m);
    m.rt = rt; m.re = re; m.s = s; m.n = n; m.cap = caps;
    m.reg = wan(rt->m, (size_t)re->nreg + 1, sizeof(int));
    int r = 0, first = -1;
    if (re->n > 4 && re->code[2] == R_CHAR && !(re->flags & RF_I) && re->code[3] < 0x10000) first = re->code[3];     /* begins with a fixed character: look for it quickly */
    for (; at <= n; at++) {
        if (first >= 0 && !(re->flags & RF_Y)) { while (at < n && s[at] != first) at++; if (at >= n) break; }
        for (int i = 0; i < 2 * re->ncap; i++) caps[i] = -1;
        m.sp = 0;
        r = go(&m, 0, at);
        if (r || re->flags & RF_Y) break;
    }
    wf(rt->m, m.reg); wf(rt->m, m.st);
    return r;
}
