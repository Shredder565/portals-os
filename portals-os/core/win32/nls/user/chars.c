/*
 * chars.c - what Unicode says about characters: types, upper and lower case, decomposition, composition, normalisation, and
 * IDNA host names (IdnToAscii). Data: ../chardata.inc (tools/gen_nls.py). Characters above U+FFFF are left as they are.
 */
#include "nls.h"
#include "../chardata.inc"
#define N(a) ((int)(sizeof(a) / sizeof(a)[0]))

void nls_ctype(wchar c, u16 t[3])
{
    int lo = 0, hi = N(ct_start) - 1;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (ct_start[m] <= c) lo = m; else hi = m - 1; }
    t[0] = ct_kind[ct_of[lo]].c1; t[1] = ct_kind[ct_of[lo]].c2; t[2] = ct_kind[ct_of[lo]].c3;
}
#define CASE(tab) \
    int lo = 0, hi = N(tab) - 1; \
    while (lo <= hi) { \
        int m = (lo + hi) / 2; \
        if (c < tab[m].a) hi = m - 1; else if (c > tab[m].z) lo = m + 1; \
        else return (c - tab[m].a) % tab[m].step ? c : (wchar)(c + tab[m].diff); \
    } \
    return c
wchar nls_upper(wchar c) { if (c < 0x80) return c >= 'a' && c <= 'z' ? c - 32 : c; CASE(case_up); }
wchar nls_lower(wchar c) { if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c; CASE(case_lo); }
int nls_ccc(wchar c)
{
    if (c < 0x300) return 0;
    int lo = 0, hi = N(ccc_runs) - 1;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (ccc_runs[m].from <= c) lo = m; else hi = m - 1; }
    return ccc_runs[lo].ccc;
}
static int find_decomp(wchar c)
{
    int lo = 0, hi = N(decomp) - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (decomp[m][0] == c) return m; if (decomp[m][0] < c) lo = m + 1; else hi = m - 1; }
    return -1;
}
int nls_compose(wchar a, wchar b)
{
    if (a >= 0x1100 && a < 0x1113 && b >= 0x1161 && b < 0x1176) return 0xAC00 + ((a - 0x1100) * 21 + (b - 0x1161)) * 28;
    if (a >= 0xAC00 && a < 0xD7A4 && !((a - 0xAC00) % 28) && b > 0x11A7 && b < 0x11C3) return a + (b - 0x11A7);
    if (b < 0x300) return 0;
    /* (few pairs per letter: a hash of the pairs, made once) */
    static u16 *tab;
    static ulock_t lk;
    u16 *t = __atomic_load_n(&tab, __ATOMIC_ACQUIRE);
    if (!t) {
        ulock(&lk);
        if (!tab) {
            t = proc_alloc(4096 * 2);
            if (!t) { uunlock(&lk); return 0; }
            memset(t, 0xFF, 4096 * 2);
            for (int i = 0; i < N(decomp); i++) {
                if (!decomp[i][2]) continue;
                int no = 0;
                for (int k = 0; k < N(no_compose); k++) if (no_compose[k] == decomp[i][0]) no = 1;
                if (no) continue;
                u32 h = (decomp[i][1] * 31u + decomp[i][2]) & 4095;
                while (t[h] != 0xFFFF) h = (h + 1) & 4095;
                t[h] = (u16)i;
            }
            __atomic_store_n(&tab, t, __ATOMIC_RELEASE);
        }
        t = tab;
        uunlock(&lk);
    }
    for (u32 h = (a * 31u + b) & 4095; t[h] != 0xFFFF; h = (h + 1) & 4095) if (decomp[t[h]][1] == a && decomp[t[h]][2] == b) return decomp[t[h]][0];
    return 0;
}
typedef struct { wchar *o; int n, max; } out_t;
static void put(out_t *o, wchar c) { if (o->n < o->max) o->o[o->n] = c; o->n++; }
static void take_apart(out_t *o, wchar c, int compatible)
{
    if (c < 0xA0) { put(o, c); return; }
    if (c >= 0xAC00 && c < 0xD7A4) { int s = c - 0xAC00; put(o, (wchar)(0x1100 + s / 588)); put(o, (wchar)(0x1161 + s % 588 / 28)); if (s % 28) put(o, (wchar)(0x11A7 + s % 28)); return; }
    int i = find_decomp(c);
    if (i >= 0) { take_apart(o, decomp[i][1], compatible); if (decomp[i][2]) take_apart(o, decomp[i][2], compatible); return; }
    if (compatible) {
        int lo = 0, hi = N(compat) - 1;
        while (lo <= hi) { int m = (lo + hi) / 2; if (compat[m].c == c) { for (int k = 0; k < compat[m].n; k++) put(o, compat_text[compat[m].at + k]); return; } if (compat[m].c < c) lo = m + 1; else hi = m - 1; }
    }
    put(o, c);
}
int nls_normalize(int form, const wchar *s, int n, wchar *out, int max)
{
    out_t o = { out, 0, max };
    for (int i = 0; i < n; i++) take_apart(&o, s[i], form >= 5);
    if (o.n > max) return -1;
    /* marks in the order of their classes */
    for (int i = 1; i < o.n; i++) {
        int c = nls_ccc(out[i]), k = i;
        wchar w = out[i];
        if (!c) continue;
        while (k > 0 && nls_ccc(out[k - 1]) > c) { out[k] = out[k - 1]; k--; }
        out[k] = w;
    }
    if (form == 2 || form == 6) return o.n;
    int w = 0, base = -1, last = 0;
    for (int i = 0; i < o.n; i++) {
        int c = nls_ccc(out[i]), x;
        if (base >= 0 && (last == 0 ? w == base + 1 : last < c) && (x = nls_compose(out[base], out[i])) != 0) { out[base] = (wchar)x; continue; }
        if (!c) { base = w; last = 0; } else last = c;
        out[w++] = out[i];
    }
    return w;
}

static int WINAPI NormalizeString(int form, const wchar *s, int n, wchar *o, int max)
{
    if (!s || n < -1 || (form != 1 && form != 2 && form != 5 && form != 6) || max < 0) return nls_fail(87);
    if (n < 0) n = (int)wcslen(s) + 1;
    if (!max) return n * 3 + 8 < n ? n : n * 3 + 8;                   /* an estimate, as Windows gives */
    wchar *t = proc_alloc(((size_t)n * 6 + 8) * 2);
    if (!t) return nls_fail(8);
    int k = nls_normalize(form, s, n, t, n * 6 + 8);
    if (k > 0 && k <= max) memcpy(o, t, (size_t)k * 2);
    proc_free(t);
    if (k > max) { nls_fail(122); return -k; }
    return k;
}
static BOOL WINAPI IsNormalizedString(int form, const wchar *s, int n)
{
    if (!s || n < -1) return nls_fail(87);
    if (n < 0) n = (int)wcslen(s);
    wchar *t = proc_alloc(((size_t)n * 6 + 8) * 2);
    if (!t) return nls_fail(8);
    int k = nls_normalize(form, s, n, t, n * 6 + 8), same = k == n && !memcmp(s, t, (size_t)n * 2);
    proc_free(t);
    TEB_LAST_ERROR(teb()) = 0;
    return same;
}

/* ---- host names (RFC 3492; the mapping of IDNA 2003: NFKC and lower case) ---- */
static u32 adapt(u32 d, u32 n, int first) { u32 k = 0; d = first ? d / 700 : d / 2; d += d / n; while (d > 455) { d /= 35; k += 36; } return k + 36 * d / (d + 38); }
static int label_out(const wchar *s, int n, wchar *o, int max)       /* one label; -1 */
{
    u32 cp[64];
    int nc = 0, k = 0, ascii = 1;
    for (int i = 0; i < n; i++) {
        if (nc == 63) return -1;
        u32 c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        if (c >= 0x80) ascii = 0;
        cp[nc++] = c;
    }
    if (ascii) { if (n > 63 || n > max) return -1; for (int i = 0; i < n; i++) o[i] = s[i]; return n; }
    static const char pre[] = "xn--";
    for (int i = 0; i < 4; i++) { if (k >= max) return -1; o[k++] = (u8)pre[i]; }
    u32 b = 0;
    for (int i = 0; i < nc; i++) if (cp[i] < 0x80) { if (k >= max) return -1; o[k++] = (wchar)cp[i]; b++; }
    u32 h = b, next = 128, delta = 0, bias = 72;
    if (b) { if (k >= max) return -1; o[k++] = '-'; }
    while (h < (u32)nc) {
        u32 m = 0xFFFFFFFF;
        for (int i = 0; i < nc; i++) if (cp[i] >= next && cp[i] < m) m = cp[i];
        delta += (m - next) * (h + 1);
        next = m;
        for (int i = 0; i < nc; i++) {
            if (cp[i] < next) delta++;
            if (cp[i] != next) continue;
            u32 q = delta;
            for (u32 j = 36;; j += 36) {
                u32 t = j <= bias ? 1 : j >= bias + 26 ? 26 : j - bias;
                if (k >= max) return -1;
                if (q < t) break;
                u32 dg = t + (q - t) % (36 - t);
                o[k++] = (wchar)(dg < 26 ? 'a' + dg : '0' + dg - 26);
                q = (q - t) / (36 - t);
            }
            o[k++] = (wchar)(q < 26 ? 'a' + q : '0' + q - 26);
            bias = adapt(delta, h + 1, h == b);
            delta = 0;
            h++;
        }
        delta++; next++;
    }
    return k > 63 ? -1 : k;
}
static int label_in(const wchar *s, int n, wchar *o, int max)        /* "xn--..." -> Unicode; -1 */
{
    if (n < 4 || (s[0] | 32) != 'x' || (s[1] | 32) != 'n' || s[2] != '-' || s[3] != '-') { if (n > max) return -1; memcpy(o, s, (size_t)n * 2); return n; }
    s += 4; n -= 4;
    u32 cp[64];
    int nc = 0, d = -1;
    for (int i = 0; i < n; i++) if (s[i] == '-') d = i;
    for (int i = 0; i < d; i++) { if (nc == 63 || s[i] >= 0x80) return -1; cp[nc++] = s[i]; }
    u32 c = 128, i = 0, bias = 72;
    for (int at = d + 1; at < n; ) {
        u32 old = i, w = 1;
        for (u32 j = 36;; j += 36) {
            if (at >= n) return -1;
            wchar x = s[at++];
            u32 dg = x >= '0' && x <= '9' ? x - '0' + 26u : (x | 32) >= 'a' && (x | 32) <= 'z' ? (u32)((x | 32) - 'a') : 99;
            if (dg > 35 || dg > (0xFFFFFFFF - i) / w) return -1;
            i += dg * w;
            u32 t = j <= bias ? 1 : j >= bias + 26 ? 26 : j - bias;
            if (dg < t) break;
            if (w > 0xFFFFFFFF / (36 - t)) return -1;
            w *= 36 - t;
        }
        if (nc == 63) return -1;
        bias = adapt(i - old, (u32)nc + 1, old == 0);
        c += i / ((u32)nc + 1); i %= (u32)nc + 1;
        if (c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return -1;
        memmove(cp + i + 1, cp + i, ((u32)nc - i) * 4);
        cp[i++] = c; nc++;
    }
    int k = 0;
    for (int j = 0; j < nc; j++) {
        if (k + 2 > max) return -1;
        if (cp[j] >= 0x10000) { o[k++] = (wchar)(0xD800 + ((cp[j] - 0x10000) >> 10)); o[k++] = (wchar)(0xDC00 + (cp[j] & 0x3FF)); } else o[k++] = (wchar)cp[j];
    }
    return k;
}
static int idn(const wchar *s, int n, wchar *out, int max, int to_ascii)
{
    if (!s || n < -1 || !n || max < 0) return nls_fail(87);
    int z = n < 0;
    if (z) n = (int)wcslen(s);
    wchar t[1024], o[600];
    int k = 0, w = 0;
    if (n > 255) return nls_fail(1213);                              /* ERROR_INVALID_NAME... of a domain */
    if (to_ascii) { wchar lc[256]; for (int i = 0; i < n; i++) lc[i] = nls_lower(s[i]); k = nls_normalize(5, lc, n, t, 1024); if (k < 0) return nls_fail(123); for (int i = 0; i < k; i++) t[i] = nls_lower(t[i]); }
    else { memcpy(t, s, (size_t)n * 2); k = n; }
    for (int i = 0; i <= k; ) {
        int e = i;
        while (e < k && t[e] != '.' && !(to_ascii && (t[e] == 0x3002 || t[e] == 0xFF0E || t[e] == 0xFF61))) e++;
        if (e == i && e < k) return nls_fail(123);                    /* an empty label */
        int r = to_ascii ? label_out(t + i, e - i, o + w, 590 - w) : label_in(t + i, e - i, o + w, 590 - w);
        if (r < 0 || w + r > 580) return nls_fail(123);              /* ERROR_INVALID_NAME */
        w += r;
        if (e >= k) break;
        o[w++] = '.';
        i = e + 1;
    }
    if (z) o[w++] = 0;
    if (!max) return w;
    if (w > max) return nls_fail(122);
    memcpy(out, o, (size_t)w * 2);
    return w;
}
static int WINAPI IdnToAscii(DWORD f, const wchar *s, int n, wchar *o, int max) { (void)f; return idn(s, n, o, max, 1); }
static int WINAPI IdnToUnicode(DWORD f, const wchar *s, int n, wchar *o, int max) { (void)f; return idn(s, n, o, max, 0); }

#define E(f) { #f, (void *)f }
static const export_t normaliz[] = { E(NormalizeString), E(IsNormalizedString), E(IdnToAscii), E(IdnToUnicode), { NULL, NULL } };
USER_DLL(normaliz, "normaliz.dll", normaliz);
USER_DLL(k32norm, "kernel32.dll", normaliz);
