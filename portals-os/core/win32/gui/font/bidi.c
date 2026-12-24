/*
 * bidi.c - the Unicode Bidirectional Algorithm and the character properties
 * text shaping needs. See bidi.h. Rule names as in UAX #9.
 */
#include "bidi.h"
#include "uctab.h"
#ifndef BIDI_ALLOC
#error "define BIDI_ALLOC and BIDI_FREE before including bidi.c"
#endif

typedef unsigned char bu8;
typedef unsigned int bu32;
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
static int uc_range(const bu32 *t, int n, bu32 cp)                    /* the value of the last entry that starts at or before cp */
{
    int lo = 0, hi = n - 1;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (t[m] >> 8 <= cp) lo = m; else hi = m - 1; }
    return (int)(t[lo] & 255);
}
int bidi_class(bu32 cp) { return cp > 0x10FFFF ? BC_L : uc_range(uc_bidi, COUNT(uc_bidi), cp); }
int uc_combining(bu32 cp) { return cp < 0x300 || cp > 0xFFFF ? 0 : uc_range(uc_ccc, COUNT(uc_ccc), cp); }
int uc_joining(bu32 cp)
{
    if (cp == 0x200D) return 4;                                       /* ZWJ */
    if (cp < 0x600 || cp >= 0x900) return uc_combining(cp) || (cp >= 0x200E && cp <= 0x200F) || (cp >= 0x202A && cp <= 0x202E) || cp == 0xFEFF ? 5 : 0;
    return uc_join[(cp - 0x600) / 2] >> (cp & 1 ? 4 : 0) & 15;
}
static bu32 pair_of(const unsigned short *t, int n, bu32 cp)
{
    if (cp > 0xFFFF) return 0;
    int lo = 0, hi = n / 2;
    while (lo < hi) { int m = (lo + hi) / 2; if (t[2 * m] < cp) lo = m + 1; else hi = m; }
    return lo < n / 2 && t[2 * lo] == cp ? t[2 * lo + 1] : 0;
}
bu32 bidi_mirror(bu32 cp) { bu32 m = pair_of(uc_mirror, COUNT(uc_mirror), cp); return m ? m : cp; }
bu32 uc_compose(bu32 a, bu32 b)
{
    int lo = 0, hi = COUNT(uc_comp) / 3;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        const unsigned short *e = uc_comp + 3 * m;
        if (e[0] < a || (e[0] == a && e[1] < b)) lo = m + 1; else hi = m;
    }
    return lo < COUNT(uc_comp) / 3 && uc_comp[3 * lo] == a && uc_comp[3 * lo + 1] == b ? uc_comp[3 * lo + 2] : 0;
}
int uc_decompose(bu32 cp, bu32 *a, bu32 *b)
{
    if (cp < 0xC0 || cp >= 0x2000) return 0;
    for (int i = 0; i < COUNT(uc_comp); i += 3) if (uc_comp[i + 2] == cp) { *a = uc_comp[i]; *b = uc_comp[i + 1]; return 1; }
    return 0;
}

#define IS_ISO(c) ((c) == BC_LRI || (c) == BC_RLI || (c) == BC_FSI)
#define REMOVED(c) ((c) == BC_LRE || (c) == BC_RLE || (c) == BC_LRO || (c) == BC_RLO || (c) == BC_PDF || (c) == BC_BN)     /* X9 */
#define MAX_DEPTH 125

/* P2, P3: the level the first strong character asks for; -1: none before end */
static int first_strong(const bu8 *c, const int *match, int i, int end)
{
    for (; i < end; i++) {
        if (c[i] == BC_L) return 0;
        if (c[i] == BC_R || c[i] == BC_AL) return 1;
        if (IS_ISO(c[i])) i = match[i] < end ? match[i] : end;          /* skip the isolate */
    }
    return -1;
}

/* N0: canonical bracket; opening brackets have the smaller code point, but for these two crossed pairs */
static int bracket(bu32 cp, bu32 *pair)
{
    const bu32 p = pair_of(uc_bracket, COUNT(uc_bracket), cp);
    if (!p) return 0;
    int open = cp < p;
    if (cp == 0x298D || cp == 0x298F) open = 1; else if (cp == 0x298E || cp == 0x2990) open = 0;
    bu32 o = open ? cp : p;                                           /* identify the pair by its opening bracket */
    if (o == 0x2329) o = 0x3008;                                       /* canonical equivalent */
    *pair = o;
    return open ? 1 : 2;
}

/* one isolating run sequence: idx[0..n) are its characters */
static void sequence(const bu32 *cps, bu8 *c, const bu8 *orig, const bu8 *lv, const int *idx, int n, int sos, int eos, int *stk)
{
    const int level = lv[idx[0]], e = level & 1 ? BC_R : BC_L;
    /* W1-W3, W4-W7 in as many passes as the rules need */
    int prev = sos;
    for (int k = 0; k < n; k++) {
        bu8 *t = &c[idx[k]];
        if (*t == BC_NSM) *t = (bu8)(IS_ISO(prev) || prev == BC_PDI ? BC_ON : prev);
        prev = *t;
    }
    int strong = sos;
    for (int k = 0; k < n; k++) {
        bu8 *t = &c[idx[k]];
        if (*t == BC_L || *t == BC_R || *t == BC_AL) strong = *t;
        else if (*t == BC_EN && strong == BC_AL) *t = BC_AN;
    }
    for (int k = 0; k < n; k++) if (c[idx[k]] == BC_AL) c[idx[k]] = BC_R;
    for (int k = 1; k + 1 < n; k++) {
        const int a = c[idx[k - 1]], b = c[idx[k + 1]];
        bu8 *t = &c[idx[k]];
        if (*t == BC_ES && a == BC_EN && b == BC_EN) *t = BC_EN;
        else if (*t == BC_CS && a == b && (a == BC_EN || a == BC_AN)) *t = (bu8)a;
    }
    for (int k = 0; k < n; k++) {
        if (c[idx[k]] != BC_ET) continue;
        int j = k;
        while (j < n && c[idx[j]] == BC_ET) j++;
        if ((k && c[idx[k - 1]] == BC_EN) || (j < n && c[idx[j]] == BC_EN)) for (int m = k; m < j; m++) c[idx[m]] = BC_EN;
        k = j - 1;
    }
    for (int k = 0; k < n; k++) { bu8 *t = &c[idx[k]]; if (*t == BC_ES || *t == BC_ET || *t == BC_CS) *t = BC_ON; }
    strong = sos;
    for (int k = 0; k < n; k++) {
        bu8 *t = &c[idx[k]];
        if (*t == BC_L || *t == BC_R) strong = *t;
        else if (*t == BC_EN && strong == BC_L) *t = BC_L;
    }
    /* N0: pairs of brackets */
    if (cps) {
        struct { bu32 p; int at; } st[63];
        int sp = 0, np = 0;                                            /* pairs in stk: opening, closing position in idx */
        for (int k = 0; k < n; k++) {
            bu32 p;
            int b = c[idx[k]] == BC_ON ? bracket(cps[idx[k]], &p) : 0;
            if (b == 1) { if (sp == 63) break; st[sp].p = p; st[sp++].at = k; }
            else if (b == 2)
                for (int j = sp - 1; j >= 0; j--) if (st[j].p == p) { stk[2 * np] = st[j].at; stk[2 * np + 1] = k; np++; sp = j; break; }
        }
        /* in the order of the opening brackets */
        for (int i = 1; i < np; i++) { int a = stk[2 * i], b = stk[2 * i + 1], j = i; for (; j > 0 && stk[2 * j - 2] > a; j--) { stk[2 * j] = stk[2 * j - 2]; stk[2 * j + 1] = stk[2 * j - 1]; } stk[2 * j] = a; stk[2 * j + 1] = b; }
        for (int i = 0; i < np; i++) {
            const int o = stk[2 * i], z = stk[2 * i + 1];
            int found_e = 0, found_o = 0;
            for (int k = o + 1; k < z && !found_e; k++) {
                int t = c[idx[k]];
                if (t == BC_EN || t == BC_AN) t = BC_R;
                if (t == e) found_e = 1; else if (t == BC_L || t == BC_R) found_o = 1;
            }
            int d = -1;
            if (found_e) d = e;
            else if (found_o) {                                         /* the direction before the pair decides */
                int ctx = sos;
                for (int k = o - 1; k >= 0; k--) { int t = c[idx[k]]; if (t == BC_EN || t == BC_AN) t = BC_R; if (t == BC_L || t == BC_R) { ctx = t; break; } }
                d = ctx != e ? ctx : e;
            }
            if (d < 0) continue;
            const int ends[2] = { o, z };
            for (int q = 0; q < 2; q++) {
                c[idx[ends[q]]] = (bu8)d;
                for (int k = ends[q] + 1; k < n && orig[idx[k]] == BC_NSM; k++) c[idx[k]] = (bu8)d;     /* marks on the bracket follow it */
            }
        }
    }
    /* N1, N2 */
    for (int k = 0; k < n; k++) {
#define NI(t) ((t) == BC_B || (t) == BC_S || (t) == BC_WS || (t) == BC_ON || IS_ISO(t) || (t) == BC_PDI)
        if (!NI(c[idx[k]])) continue;
        int j = k;
        while (j < n && NI(c[idx[j]])) j++;
        int a = k ? c[idx[k - 1]] : sos, b = j < n ? c[idx[j]] : eos;
        if (a == BC_EN || a == BC_AN) a = BC_R;
        if (b == BC_EN || b == BC_AN) b = BC_R;
        for (int m = k; m < j; m++) c[idx[m]] = (bu8)(a == b ? a : e);
        k = j - 1;
#undef NI
    }
}

int bidi_levels(const bu32 *cps, const bu8 *cls, int n, int base, bu8 *lv)
{
    if (n <= 0) return base == 1;
    /* c: working classes, orig: the given ones; match: isolate initiator <-> PDI (n: none); idx, stk: scratch */
    bu8 *mem = BIDI_ALLOC((unsigned long long)n * (2 + 4 * sizeof(int)) + 64);
    if (!mem) return -1;
    int *match = (int *)(void *)mem, *idx = match + n, *stk = idx + n;               /* stk: 2 n */
    bu8 *c = (bu8 *)(stk + 2 * n), *orig = c + n;
    for (int i = 0; i < n; i++) orig[i] = c[i] = cls ? cls[i] : (bu8)bidi_class(cps[i]);
    /* BD9 */
    int sp = 0;
    for (int i = 0; i < n; i++) match[i] = n;
    for (int i = 0; i < n; i++) {
        if (IS_ISO(c[i])) stk[sp++] = i;
        else if (c[i] == BC_PDI && sp) { int o = stk[--sp]; match[o] = i; match[i] = o; }
        else if (c[i] == BC_B) sp = 0;
    }
    int para = base == 1;
    if (base == 2) { int e = 0; while (e < n && orig[e] != BC_B) e++; para = first_strong(orig, match, 0, e) == 1; }
    /* X1-X8 */
    struct { bu8 level, over, iso; } st[MAX_DEPTH + 2];
    int top = 0, ovi = 0, ove = 0, valid = 0;
    st[0].level = (bu8)para; st[0].over = 255; st[0].iso = 0;
    for (int i = 0; i < n; i++) {
        const int t = orig[i];
        const int nr = (st[top].level + 1) | 1, nl = (st[top].level + 2) & ~1;            /* the next odd, even level */
        if (t == BC_RLE || t == BC_LRE || t == BC_RLO || t == BC_LRO) {
            const int nx = t == BC_RLE || t == BC_RLO ? nr : nl;
            lv[i] = st[top].level;
            if (nx <= MAX_DEPTH && !ovi && !ove) { top++; st[top].level = (bu8)nx; st[top].over = t == BC_RLO ? BC_R : t == BC_LRO ? BC_L : 255; st[top].iso = 0; }
            else if (!ovi) ove++;
        } else if (IS_ISO(t)) {
            lv[i] = st[top].level;
            if (st[top].over != 255) c[i] = st[top].over;
            const int rtl = t == BC_RLI || (t == BC_FSI && first_strong(orig, match, i + 1, match[i]) == 1), nx = rtl ? nr : nl;
            if (nx <= MAX_DEPTH && !ovi && !ove) { valid++; top++; st[top].level = (bu8)nx; st[top].over = 255; st[top].iso = 1; }
            else ovi++;
        } else if (t == BC_PDI) {
            if (ovi) ovi--;
            else if (valid) { ove = 0; while (!st[top].iso) top--; top--; valid--; }
            lv[i] = st[top].level;
            if (st[top].over != 255) c[i] = st[top].over;
        } else if (t == BC_PDF) {
            if (!ovi) { if (ove) ove--; else if (!st[top].iso && top) top--; }
            lv[i] = st[top].level;
        } else if (t == BC_B) { lv[i] = (bu8)para; top = 0; ovi = ove = valid = 0; }
        else { lv[i] = st[top].level; if (st[top].over != 255 && t != BC_BN) c[i] = st[top].over; }
    }
    /* X10: isolating run sequences, over the characters X9 leaves */
    for (int i = 0; i < n; i++) {
        if (REMOVED(orig[i])) continue;
        int p = i - 1;                                                                 /* the start of a level run? */
        while (p >= 0 && REMOVED(orig[p])) p--;
        if (p >= 0 && lv[p] == lv[i]) continue;
        if (orig[i] == BC_PDI && match[i] < n && match[i] >= 0) continue;                /* it goes on after its initiator */
        int k = 0, at = i, last;
        for (;;) {
            last = at;
            for (; at < n; at++) { if (REMOVED(orig[at])) continue; if (lv[at] != lv[i]) break; idx[k++] = last = at; }
            if (IS_ISO(orig[last]) && match[last] < n) { at = match[last]; continue; }
            break;
        }
        const int prev = p >= 0 ? lv[p] : para;
        int q = last + 1;
        while (q < n && REMOVED(orig[q])) q++;
        const int next = IS_ISO(orig[last]) || q >= n ? para : lv[q];
        const int a = prev > lv[i] ? prev : lv[i], b = next > lv[i] ? next : lv[i];
        sequence(cps, c, orig, lv, idx, k, a & 1 ? BC_R : BC_L, b & 1 ? BC_R : BC_L, stk);
    }
    /* I1, I2; removed characters take the level before them */
    for (int i = 0; i < n; i++) {
        if (REMOVED(orig[i])) { lv[i] = i ? lv[i - 1] : (bu8)para; continue; }
        if (lv[i] & 1) { if (c[i] == BC_L || c[i] == BC_EN || c[i] == BC_AN) lv[i]++; }
        else if (c[i] == BC_R) lv[i]++;
        else if (c[i] == BC_AN || c[i] == BC_EN) lv[i] += 2;
    }
    /* L1: separators, and white space before them or at the end, to the paragraph level */
    int reset = 1;
    for (int i = n - 1; i >= 0; i--) {
        const int t = orig[i];
        if (t == BC_B || t == BC_S) { lv[i] = (bu8)para; reset = 1; }
        else if (t == BC_WS || IS_ISO(t) || t == BC_PDI || REMOVED(t)) { if (reset) lv[i] = (bu8)para; }
        else reset = 0;
    }
    BIDI_FREE(mem);
    return para;
}

void bidi_reorder(const bu8 *lv, int n, int *order)
{
    int hi = 0, lo = 256;
    for (int i = 0; i < n; i++) { order[i] = i; if (lv[i] > hi) hi = lv[i]; if ((lv[i] & 1) && lv[i] < lo) lo = lv[i]; }
    for (int l = hi; l >= lo; l--)
        for (int i = 0; i < n; i++) {
            if (lv[i] < l) continue;
            int j = i;
            while (j < n && lv[j] >= l) j++;
            for (int a = i, b = j - 1; a < b; a++, b--) { int t = order[a]; order[a] = order[b]; order[b] = t; }
            i = j;
        }
}
