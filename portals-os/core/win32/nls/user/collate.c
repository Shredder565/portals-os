/*
 * collate.c - the order of texts: the Unicode Collation Algorithm on the default table (../collate.inc) with what the
 * languages of locale.c change: Swedish and Finnish (z å ä ö), Danish and Norwegian (z æ ø å), Spanish (n ñ), Polish, Czech
 * (č, ch, ř, š, ž), Hungarian (cs, gy, sz ... ö ü), Turkish (ç ğ ı ö ş ü), Ukrainian (ґ є і ї), Russian (й).
 *
 * Words are compared like Windows' "word sort": first the letters (punctuation < digits < letters; a hyphen and an
 * apostrophe count only if all else is equal, unless SORT_STRINGSORT), then accents, then case (small letters first), then
 * wide and narrow forms. Chinese characters: in the order of the locale's own code page - for GBK and Big5 that is by
 * sound and by strokes for the common ones, for Shift-JIS and Korean the order of their standards; elsewhere by their
 * number. This is not the order of Windows' tables in every detail.
 */
#include "nls.h"
#include "../collate.inc"
#define N(a) ((int)(sizeof(a) / sizeof(a)[0]))
#define NORM_IGNORECASE 1
#define NORM_IGNORENONSPACE 2
#define NORM_IGNORESYMBOLS 4
#define SORT_DIGITSASNUMBERS 8
#define LINGUISTIC_IGNORECASE 0x10
#define LINGUISTIC_IGNOREDIACRITIC 0x20
#define SORT_STRINGSORT 0x1000
#define NORM_IGNOREKANATYPE 0x10000
#define NORM_IGNOREWIDTH 0x20000

typedef struct { u32 p; u16 s, t; } ce;
typedef struct { ce *v; int n, cap; ce small[96]; int bad; } ces;
static void add(ces *o, u32 p, u32 s, u32 t)
{
    if (o->n == o->cap) {
        ce *v = proc_alloc((size_t)o->cap * 2 * sizeof *v);
        if (!v) { o->bad = 1; return; }
        memcpy(v, o->v, (size_t)o->n * sizeof *v);
        if (o->v != o->small) proc_free(o->v);
        o->v = v; o->cap *= 2;
    }
    o->v[o->n++] = (ce){ p, (u16)s, (u16)t };
}
#define P_HANGUL 0x8000u                                             /* syllables, then the Chinese characters, then what is not in the table */
#define P_HAN    0xB000u
#define P_REST   0x30000u

static int lang_is(const char *l, const char *t) { return l[0] == t[0] && l[1] == t[1]; }
/* a letter of the language's own at s: characters used, 0 */
static int tailored(const char *lang, const wchar *s, int n, u32 *p, u32 *sec, int *caps)
{
    wchar c[3];
    int used[3], k = 0;
    for (int i = 0; k < 3 && i < n; k++) {                           /* up to three letters, composed */
        c[k] = s[i++];
        for (int x; i < n && s[i] >= 0x300 && s[i] < 0x370 && (x = nls_compose(c[k], s[i])) != 0; i++) c[k] = (wchar)x;
        used[k] = i;
    }
    int best = 0;
    for (int i = 0; i < N(col_tailor); i++) {
        if (!lang_is(lang, col_tailor[i].lang)) continue;
        const u16 *t = col_tailor[i].s;
        int m = 0;
        while (m < 3 && t[m] && m < k && (lang_is(lang, "tr") && c[m] == 'I' ? 0x131 : nls_lower(c[m])) == t[m]) m++;
        if (t[m < 3 ? m : 2] && m < 3) continue;
        if (!m || used[m - 1] <= best) continue;
        best = used[m - 1];
        *p = col_tailor[i].prim; *sec = col_tailor[i].sec;
        *caps = c[0] != nls_lower(c[0]);
    }
    return best;
}
static void collect(const nls_loc *l, u32 flags, const wchar *s, int n, ces *o, int *hyphens)
{
    const char *lang = nls_lang(l);
    int own = 0;
    for (int i = 0; i < N(col_tailor); i++) if (lang_is(lang, col_tailor[i].lang)) own = 1;
    u32 cp = nls_codepage(l);
    if (cp != 932 && cp != 936 && cp != 949 && cp != 950) cp = 0;
    o->v = o->small; o->n = 0; o->cap = N(o->small); o->bad = 0;
    *hyphens = 0;
    for (int i = 0; i < n && !o->bad; i++) {
        wchar c = s[i];
        u32 p, sec = 0;
        int caps, k;
        if (own && (c >= 'A') && (k = tailored(lang, s + i, n - i, &p, &sec, &caps)) > 0) { add(o, p, sec ? sec + 40 : 1, caps ? 8 : 2); i += k - 1; continue; }
        if ((flags & SORT_DIGITSASNUMBERS) && c >= '0' && c <= '9') {      /* the number of digits, then the digits */
            int e = i;
            while (i + 1 < n && s[i] == '0' && s[i + 1] >= '0' && s[i + 1] <= '9') i++;
            for (e = i; e < n && s[e] >= '0' && s[e] <= '9'; e++) { }
            add(o, COL_FIRST_DIGIT, 1, 2);
            add(o, (u32)(e - i), 1, 2);
            for (; i < e; i++) add(o, (u32)(s[i] - '0' + 1), 1, 2);
            i = e - 1;
            continue;
        }
        if (c >= 0xAC00 && c < 0xD7A4) { add(o, P_HANGUL + (c - 0xAC00u), 1, 2); continue; }
        if ((c >= 0x4E00 && c < 0xA000) || (c >= 0x3400 && c < 0x4DC0) || (c >= 0xF900 && c < 0xFB00)) {
            u8 b[2];
            add(o, cp && nls_cp_out(cp, c, b) == 2 ? P_HAN + ((u32)b[0] << 8 | b[1]) : P_HAN + 0x10000u + c, 1, 2);
            continue;
        }
        if (!(flags & SORT_STRINGSORT) && (c == '-' || c == '\'' || c == 0x2010 || c == 0x2011 || c == 0xAD)) { *hyphens += (i + 1) * (c == '-' ? 3 : 5); continue; }
        u16 x = col_index[col_page[c >> 6]][c & 63];
        if (x == 0xFFFF) { add(o, P_REST + c, 1, 2); continue; }
        for (;; x++) { u32 e = col_ce[x] & 0x7FFFFFFF; if (e) add(o, e >> 16, (e >> 6) & 1023, e & 63); if (col_ce[x] >> 31) break; }
    }
}
static int is_symbol(u32 p) { return p && p < COL_FIRST_DIGIT; }
/* the case and width of a tertiary weight (DUCET: 2 small, 3 wide small, 8 capital, 9 wide capital, 0xE Hiragana, 0x11 Katakana, 0x12 narrow Katakana ...) */
static u32 tert(u32 t, u32 flags)
{
    if (flags & NORM_IGNOREWIDTH) t = t == 3 ? 2 : t == 9 ? 8 : t == 0x12 ? 0x11 : t;
    if ((flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE)) && t >= 8 && t <= 12) t = t == 9 ? 3 : 2;
    if (flags & NORM_IGNOREKANATYPE) t = t == 0x11 ? 0xE : t == 0x13 ? 0xF : t == 0x10 ? 0xD : t;
    return t;
}
/* the weights of one level, one after the other: the next one that is not zero, 0 at the end */
static u32 next(const ces *c, int *i, int level, u32 flags)
{
    while (*i < c->n) {
        const ce *e = &c->v[(*i)++];
        if ((flags & NORM_IGNORESYMBOLS) && is_symbol(e->p)) continue;
        if (level == 2 && !e->p && (flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC))) continue;
        u32 v = level == 0 ? e->p : level == 1 ? e->s : tert(e->t, flags);
        if (v) return v;
    }
    return 0;
}
int nls_compare(const nls_loc *l, u32 flags, const wchar *a, int na, const wchar *b, int nb)
{
    while (na && nb && *a == *b && (na == 1 || a[1] < 0x300) && (nb == 1 || b[1] < 0x300) && *a < 0x80 && *a != '-' && *a != '\'' && !(flags & SORT_DIGITSASNUMBERS) && lang_is(nls_lang(l), "en")) { a++; b++; na--; nb--; }
    ces x, y;
    int hx, hy, r = 2;
    collect(l, flags, a, na, &x, &hx);
    collect(l, flags, b, nb, &y, &hy);
    for (int level = 0; level < 3 && r == 2; level++) {
        if (level == 1 && (flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC))) continue;
        for (int i = 0, j = 0;;) {
            u32 p = next(&x, &i, level, flags), q = next(&y, &j, level, flags);
            if (p != q) { r = p < q ? 1 : 3; break; }
            if (!p) break;
        }
    }
    if (r == 2 && hx != hy && !(flags & NORM_IGNORESYMBOLS)) r = hx < hy ? 1 : 3;
    if (x.v != x.small) proc_free(x.v);
    if (y.v != y.small) proc_free(y.v);
    return r;
}
int nls_sortkey(const nls_loc *l, u32 flags, const wchar *s, int n, u8 *o, int max)
{
    ces x;
    int h, k = 0, bad = 0;
    collect(l, flags, s, n, &x, &h);
#define OUT(b) do { if (k < max) o[k] = (u8)(b); else if (max) bad = 1; k++; } while (0)
    for (int level = 0; level < 3; level++) {
        u32 v;
        if (!(level == 1 && (flags & (NORM_IGNORENONSPACE | LINGUISTIC_IGNOREDIACRITIC))))
            for (int i = 0; (v = next(&x, &i, level, flags)) != 0; ) {
                if (level == 0) { v += 0x020202; OUT(v >> 16); OUT((v >> 8 & 255) < 2 ? 2 : v >> 8); OUT(v); }        /* (three bytes; 0 and 1 are the ends) */
                else if (level == 1) { OUT(2 + v / 250); OUT(2 + v % 250); }
                else OUT(v + 1);
            }
        OUT(1);
    }
    if (h && !(flags & NORM_IGNORESYMBOLS)) { OUT(2 + (h >> 14 & 127)); OUT(2 + (h >> 7 & 127)); OUT(2 + (h & 127)); }
    OUT(1); OUT(0);
#undef OUT
    if (x.v != x.small) proc_free(x.v);
    return bad ? 0 : k;
}
