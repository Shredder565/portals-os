/*
 * url.c - addresses: resolving against a base, normalising, origins. The
 * rules of the URL standard that matter for http, https, file, about, data,
 * mailto and javascript; names and passwords in an address are dropped,
 * international host names become punycode.
 */
#include "wint.h"

typedef struct { char *o; int n, cap, bad; } Out;
static void oc(Out *o, int c) { if (o->n + 1 >= o->cap) { o->bad = 1; return; } o->o[o->n++] = (char)c; o->o[o->n] = 0; }
static void os(Out *o, const char *s, int n) { for (int i = 0; i < n; i++) oc(o, s[i]); }
static void opct(Out *o, int c) { oc(o, '%'); oc(o, "0123456789ABCDEF"[c >> 4 & 15]); oc(o, "0123456789ABCDEF"[c & 15]); }
/* copies s, percent-encoding what may not stand in this part */
static void oenc(Out *o, const char *s, int n, const char *also)
{
    for (int i = 0; i < n; i++) {
        int c = (u8)s[i];
        if (c == '\t' || c == '\n' || c == '\r') continue;
        if (c <= 32 || c >= 127 || strchr(also, c)) opct(o, c); else oc(o, c);
    }
}
static NOINLINE int scheme_len(const char *s)
{
    if (!((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z'))) return 0;
    int i = 1;
    while ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '+' || s[i] == '-' || s[i] == '.') i++;
    return s[i] == ':' ? i : 0;
}
static int special(const char *s) { return istarts(s, "http:") || istarts(s, "https:") || istarts(s, "file:"); }

/* RFC 3492: one label of code points -> "xn--..." */
static int puny(Out *o, const u32 *cp, int n)
{
    int b = 0, h, delta = 0, bias = 72;
    u32 cur = 128;
    os(o, "xn--", 4);
    for (int i = 0; i < n; i++) if (cp[i] < 128) { oc(o, (int)cp[i]); b++; }
    h = b;
    if (b) oc(o, '-');
    while (h < n) {
        u32 m = 0x7FFFFFFF;
        for (int i = 0; i < n; i++) if (cp[i] >= cur && cp[i] < m) m = cp[i];
        if ((m - cur) > (u32)(0x7FFFFFFF - delta) / (u32)(h + 1)) return 0;
        delta += (int)(m - cur) * (h + 1);
        cur = m;
        for (int i = 0; i < n; i++) {
            if (cp[i] < cur && ++delta == 0) return 0;
            if (cp[i] != cur) continue;
            int q = delta;
            for (int k = 36;; k += 36) {
                int t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
                if (q < t) break;
                int d = t + (q - t) % (36 - t);
                oc(o, d < 26 ? 'a' + d : '0' + d - 26);
                q = (q - t) / (36 - t);
            }
            oc(o, q < 26 ? 'a' + q : '0' + q - 26);
            int d2 = h == b ? delta / 700 : delta / 2, kk = 0;
            d2 += d2 / (h + 1);
            while (d2 > 455) { d2 /= 35; kk += 36; }
            bias = kk + 36 * d2 / (d2 + 38);
            delta = 0; h++;
        }
        delta++; cur++;
    }
    return 1;
}
/* the host s[0..n) into o, lower case, checked; 0 if it is none */
static int host_out(Out *o, const char *s, int n)
{
    char d[1024];
    int k = 0;
    if (n <= 0 || n > 1000) return 0;
    if (s[0] == '[') {
        if (s[n - 1] != ']') return 0;
        for (int i = 1; i < n - 1; i++) if (!strchr("0123456789abcdefABCDEF:.", s[i]) || !s[i]) return 0;
        for (int i = 0; i < n; i++) oc(o, lower((u8)s[i]));
        return 1;
    }
    for (int i = 0; i < n; i++) {                       /* percent escapes are undone first */
        int c = (u8)s[i];
        if (c == '%') {
            int h = i + 2 < n ? 0 : -1;
            for (int j = 1; j <= 2 && h >= 0; j++) { int x = lower((u8)s[i + j]); x = x >= '0' && x <= '9' ? x - '0' : x >= 'a' && x <= 'f' ? x - 'a' + 10 : -1; h = x < 0 ? -1 : h * 16 + x; }
            if (h < 0) return 0;
            c = h; i += 2;
        }
        d[k++] = (char)c;
    }
    for (int i = 0; i < k; ) {
        u32 lab[256];
        int m = 0, uni = 0, end = 0;
        while (i < k) {
            u32 c = (u32)utf8_next(d, k, &i);
            if (c == '.' || c == 0x3002 || c == 0xFF0E) { end = 1; break; }
            if (c < 0x80) { c = (u32)lower((int)c); if (c <= 32 || c == 127 || strchr("#/:<>?@[\\]^|%\"`{}", (int)c)) return 0; }
            else { uni = 1; if (c == 0xFFFD || (c >= 0x2000 && c < 0x2070)) return 0; if ((c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F)) c += 32; }
            if (m >= 250) return 0;
            lab[m++] = c;
        }
        if (uni) { if (!puny(o, lab, m)) return 0; } else for (int j = 0; j < m; j++) oc(o, (int)lab[j]);
        if (end) oc(o, '.');
        else if (!m) break;
    }
    return 1;
}
/* path s (starting with '/') with "." and ".." taken out; min: o->n may not shrink below it */
static void path_out(Out *o, const char *s, int n)
{
    int root = o->n;
    for (int i = 0; i < n; ) {
        int j = i + (s[i] == '/');
        int e = j;
        while (e < n && s[e] != '/') e++;
        int len = e - j, last = e >= n;
        const char *g = s + j;
        int dot = (len == 1 && g[0] == '.') || (len == 3 && ieqn(g, "%2e", 3));
        int dd = (len == 2 && g[0] == '.' && g[1] == '.') || (len == 4 && (ieqn(g, ".%2e", 4) || ieqn(g, "%2e.", 4))) || (len == 6 && ieqn(g, "%2e%2e", 6));
        if (dd) { while (o->n > root && o->o[o->n - 1] != '/') o->n--; if (o->n > root) o->n--; o->o[o->n] = 0; if (last) oc(o, '/'); }
        else if (dot) { if (last) oc(o, '/'); }
        else { oc(o, '/'); oenc(o, g, len, "\"<>`{}"); }
        i = e;
    }
    if (o->n == root) oc(o, '/');
}

int web_url_join(const char *base, const char *rel, char *out, int cap)
{
    char clean[WEB_URL_MAX];
    Out o = { out, 0, cap, 0 };
    if (cap < 8) return 0;
    out[0] = 0;
    if (!rel) return 0;
    while (*rel && (u8)*rel <= 32) rel++;
    int n = (int)strlen(rel);
    while (n && (u8)rel[n - 1] <= 32) n--;
    if (scheme_len(rel) && !special(rel)) {              /* data:, about:, mailto:, javascript: ... are kept as they are */
        int sl = scheme_len(rel);
        for (int i = 0; i < sl; i++) oc(&o, lower((u8)rel[i]));
        for (int i = sl; i < n; i++) { int c = (u8)rel[i]; if (c == '\n' || c == '\r' || c == '\t') { if (istarts(rel, "javascript:")) opct(&o, c); continue; } if (c < 32 || c >= 127) opct(&o, c); else oc(&o, c); }
        return !o.bad;
    }
    int k = 0;
    for (int i = 0; i < n; i++) { if (rel[i] == '\t' || rel[i] == '\n' || rel[i] == '\r') continue; if (k >= (int)sizeof clean - 1) return 0; clean[k++] = rel[i]; }
    clean[k] = 0;
    const char *r = clean;
    int sl = scheme_len(r);
    const char *b = base && special(base) ? base : NULL;
    char sch[8];
    if (sl < 0 || sl > 7) return 0;
    if (sl) {
        for (int i = 0; i < sl; i++) sch[i] = (char)lower((u8)r[i]);
        sch[sl] = 0;
        r += sl + 1;
        if (b && istarts(b, sch) && b[sl] == ':' && r[0] != '/' && r[0] != '\\' && strcmp(sch, "file")) sl = 0;   /* "http:page": relative */
        else b = NULL;
    } else if (!b) { if (base && *base && r[0] == '#') { int bl = (int)strcspn(base, "#"); os(&o, base, bl); oenc(&o, r, (int)strlen(r), "\"<>`"); return !o.bad; } return 0; }
    else { int i = 0; while (b[i] != ':' && i < 7) { sch[i] = b[i]; i++; } sch[i] = 0; }
    int file = !strcmp(sch, "file");
    os(&o, sch, (int)strlen(sch)); os(&o, "://", 3);
    /* the pieces of the base */
    const char *ba = NULL, *bp = "", *bq = "";
    int bal = 0, bpl = 0, bql = 0;
    if (b) {
        ba = strstr(b, "://"); ba = ba ? ba + 3 : b;
        bal = (int)strcspn(ba, "/?#"); bp = ba + bal; bpl = (int)strcspn(bp, "?#"); bq = bp + bpl; bql = (int)strcspn(bq, "#");
    }
    int have_auth = (r[0] == '/' || r[0] == '\\') && (r[1] == '/' || r[1] == '\\');
    if (!b || have_auth) {
        while (*r == '/' || *r == '\\') { r++; if (file && have_auth && r - clean >= 2 && r[-1] != 0 && r[-2] != ':' && (r[-2] == '/' || r[-2] == '\\')) break; if (file && !have_auth) break; }
        if (file) {                                       /* file:///C:/x, file://C:/x: no host */
            int al = (int)strcspn(r, "/\\?#");
            if (al && !(al == 2 && (r[1] == ':' || r[1] == '|'))) { if (al == 9 && ieqn(r, "localhost", 9)) r += al; else if (have_auth) return 0; }
        } else {
            int al = (int)strcspn(r, "/\\?#");
            const char *at = NULL;
            for (int i = 0; i < al; i++) if (r[i] == '@') at = r + i;
            const char *h = at ? at + 1 : r, *he = r + al, *pc = NULL;
            for (const char *q = he; q > h; q--) { if (q[-1] == ']') break; if (q[-1] == ':') { pc = q - 1; break; } }
            if (!host_out(&o, h, (int)((pc ? pc : he) - h))) return 0;
            if (pc) {
                int port = 0;
                for (const char *q = pc + 1; q < he; q++) { if (*q < '0' || *q > '9') return 0; port = port * 10 + *q - '0'; if (port > 65535) return 0; }
                if (pc + 1 < he && port != (!strcmp(sch, "http") ? 80 : 443)) { char t[16]; snprintf(t, sizeof t, ":%d", port); os(&o, t, (int)strlen(t)); }
            }
            r += al;
        }
        b = NULL; bpl = 0; bql = 0; bp = "";
        have_auth = 1;
    } else os(&o, ba, bal);
    int pl = (int)strcspn(r, "?#");
    char path[WEB_URL_MAX * 2];
    int pn = 0;
    if (!have_auth && pl == 0) { path_out(&o, bp, bpl); }
    else {
        if (!have_auth && r[0] != '/' && r[0] != '\\') { int e = bpl; while (e > 0 && bp[e - 1] != '/') e--; if (e > WEB_URL_MAX) return 0; memcpy(path, bp, (size_t)e); pn = e; }
        if (!pn && r[0] != '/' && r[0] != '\\') path[pn++] = '/';
        for (int i = 0; i < pl && pn < (int)sizeof path; i++) path[pn++] = r[i] == '\\' ? '/' : r[i];
        path_out(&o, path, pn);
    }
    r += pl;
    if (*r == '?') { int q = (int)strcspn(r, "#"); oenc(&o, r, q, "\"<>'"); r += q; }
    else if (!have_auth && pl == 0) oenc(&o, bq, bql, "\"<>'");
    if (*r == '#') oenc(&o, r, (int)strlen(r), "\"<>`");
    return !o.bad;
}

int web_url_origin(const char *u, char *out, int cap)
{
    if (!u || (!istarts(u, "http://") && !istarts(u, "https://"))) { snprintf(out, (size_t)cap, "null"); return 0; }
    const char *h = strstr(u, "://") + 3;
    int n = (int)(h - u) + (int)strcspn(h, "/?#");
    snprintf(out, (size_t)cap, "%.*s", n, u);
    return n < cap;
}
int web_url_host(const char *u, char *out, int cap)
{
    out[0] = 0;
    if (!u || (!istarts(u, "http://") && !istarts(u, "https://"))) return 0;
    const char *h = strstr(u, "://") + 3;
    int n = h[0] == '[' ? (int)strcspn(h, "]") + 1 : (int)strcspn(h, ":/?#");
    snprintf(out, (size_t)cap, "%.*s", n, h);
    return n > 0 && n < cap;
}
int web_same_origin(const char *a, const char *b)
{
    char x[1100], y[1100];
    return web_url_origin(a, x, sizeof x) && web_url_origin(b, y, sizeof y) && !strcmp(x, y);
}
