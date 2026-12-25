/*
 * net.c - the requests of Dimensions. A few threads take jobs from a list and
 * do them with winhttp (HTTP/2, gzip and deflate, TLS with the system's
 * trusted roots; a certificate that is not in order ends the request, there
 * is no way around it). Redirects are followed here and not by winhttp, so
 * that every step gets the right cookies and an https address never leads to
 * an http one unnoticed. Cookies and the cache live in memory only and are
 * gone when the program ends. Other sites' cookies are neither sent nor kept.
 */
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include "net.h"
#include <winhttp.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#define WINHTTP_DECOMPRESSION_FLAG_ALL 3
#endif
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#endif
#ifndef WINHTTP_OPTION_HTTP_PROTOCOL_USED
#define WINHTTP_OPTION_HTTP_PROTOCOL_USED 134
#endif
#define THREADS 6
#define MAX_DOC (48 << 20)
#define MAX_PART (24 << 20)
#define CACHE_MAX (24 << 20)

static HWND to;
static UINT to_msg;
static HINTERNET session;
static CRITICAL_SECTION lock;
static HANDLE wake;
static Job *queue;
static LONG running[THREADS];                 /* the serial each thread works for */
static volatile LONG stopped[THREADS];

static char *dup(const char *s) { return s ? _strdup(s) : NULL; }
static int lo(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int starts(const char *s, const char *p) { for (; *p; s++, p++) if (lo((unsigned char)*s) != lo((unsigned char)*p)) return 0; return 1; }
static int same(const char *a, const char *b) { return !_stricmp(a, b); }

/* ==== sites =================================================================================== */
static int is_ip(const char *h) { if (*h == '[') return 1; for (; *h; h++) if (!((*h >= '0' && *h <= '9') || *h == '.')) return 0; return 1; }
/* the part of a host that one owner has: the last two names, three where the second level is a public one (co.uk) */
static const char *site_of(const char *h)
{
    static const char *const second[] = { "co", "com", "org", "net", "ac", "gov", "edu", "or", "ne", "go", "gob", "gv", "mil" };
    const char *dot[3] = { NULL, NULL, NULL };
    if (is_ip(h)) return h;
    for (const char *p = h; *p; p++) if (*p == '.') { dot[2] = dot[1]; dot[1] = dot[0]; dot[0] = p; }
    if (!dot[0] || !dot[1]) return h;
    int pub = 0;
    if (strlen(dot[0] + 1) == 2) for (int i = 0; i < (int)(sizeof second / sizeof *second); i++) { size_t n = strlen(second[i]); if ((size_t)(dot[0] - dot[1] - 1) == n && !strncmp(dot[1] + 1, second[i], n)) pub = 1; }
    static const char *const hosters[] = { "github.io", "gitlab.io", "pages.dev", "workers.dev", "netlify.app", "vercel.app", "blogspot.com", "herokuapp.com", "web.app", "firebaseapp.com" };
    for (int i = 0; i < (int)(sizeof hosters / sizeof *hosters); i++) if (!strcmp(dot[1] + 1, hosters[i])) pub = 1;
    if (!pub) return dot[1] + 1;
    return dot[2] ? dot[2] + 1 : h;
}
int net_same_site(const char *a, const char *b)
{
    char x[300], y[300];
    if (!web_url_host(a, x, sizeof x) || !web_url_host(b, y, sizeof y)) return 0;
    return !strcmp(site_of(x), site_of(y));
}
int net_is_local(const char *u)
{
    char h[300];
    if (!web_url_host(u, h, sizeof h)) return 0;
    size_t n = strlen(h);
    return is_ip(h) || !strcmp(h, "localhost") || (n > 6 && !strcmp(h + n - 6, ".local")) || !strchr(h, '.');
}

/* ==== trackers ================================================================================= */
static const struct { const char *host, *path; int third; } track[] = {
    { "doubleclick.net", 0, 0 }, { "googlesyndication.com", 0, 0 }, { "googleadservices.com", 0, 0 }, { "google-analytics.com", 0, 0 }, { "googletagmanager.com", 0, 0 }, { "googletagservices.com", 0, 0 }, { "adservice.google.com", 0, 0 },
    { "amazon-adsystem.com", 0, 0 }, { "adnxs.com", 0, 0 }, { "criteo.com", 0, 0 }, { "criteo.net", 0, 0 }, { "taboola.com", 0, 1 }, { "outbrain.com", 0, 1 }, { "scorecardresearch.com", 0, 0 }, { "quantserve.com", 0, 0 }, { "rubiconproject.com", 0, 0 },
    { "pubmatic.com", 0, 1 }, { "openx.net", 0, 0 }, { "moatads.com", 0, 0 }, { "adsrvr.org", 0, 0 }, { "hotjar.com", 0, 1 }, { "mixpanel.com", 0, 1 }, { "segment.io", 0, 1 }, { "fullstory.com", 0, 1 }, { "chartbeat.com", 0, 1 }, { "newrelic.com", 0, 1 },
    { "facebook.com", "/tr", 1 }, { "connect.facebook.net", 0, 1 }, { "analytics.twitter.com", 0, 0 }, { "ads-twitter.com", 0, 0 }, { "bat.bing.com", 0, 0 } };
int net_is_tracker(const char *u, const char *page)
{
    char h[300];
    if (!web_url_host(u, h, sizeof h)) return 0;
    size_t n = strlen(h);
    for (int i = 0; i < (int)(sizeof track / sizeof *track); i++) {
        size_t k = strlen(track[i].host);
        if (n < k || strcmp(h + n - k, track[i].host) || (n > k && h[n - k - 1] != '.')) continue;
        if (track[i].path) { const char *p = strstr(u, "://"); p = p ? strchr(p + 3, '/') : NULL; size_t q = strlen(track[i].path); if (!p || strncmp(p, track[i].path, q) || (p[q] && p[q] != '/' && p[q] != '?')) continue; }
        if (net_same_site(u, page)) continue;                  /* the company's own pages work */
        return 1;
    }
    return 0;
}

/* ==== cookies ==================================================================================== */
typedef struct Cookie { struct Cookie *next; char *host, *path, *name, *value; int hostonly, secure, httponly; long long expires, made; } Cookie;      /* expires 0: with the program */
static Cookie *jar;
static int njar;
static long long now_s(void) { return (long long)time(NULL); }
static void ck_free(Cookie *c) { free(c->host); free(c->path); free(c->name); free(c->value); free(c); njar--; }
static int host_in(const char *h, const char *dom) { size_t n = strlen(h), k = strlen(dom); return n >= k && !strcmp(h + n - k, dom) && (n == k || (h[n - k - 1] == '.' && !is_ip(h))); }
static void url_path(const char *u, char *o, int cap)
{
    const char *p = strstr(u, "://");
    p = p ? strpbrk(p + 3, "/?#") : NULL;
    int n = p && *p == '/' ? (int)strcspn(p, "?#") : 0;
    snprintf(o, (size_t)cap, "%.*s", n ? n : 1, n ? p : "/");
}
static int path_in(const char *p, const char *cp) { size_t n = strlen(cp); return !strncmp(p, cp, n) && (!p[n] || p[n] == '/' || (n && cp[n - 1] == '/')); }
char *net_cookies(const char *url, const char *page, int script)
{
    char h[300], p[1024], *o = NULL;
    size_t n = 0;
    int https = starts(url, "https:");
    if (!web_url_host(url, h, sizeof h) || (page && !net_same_site(url, page))) return NULL;
    url_path(url, p, sizeof p);
    long long t = now_s();
    EnterCriticalSection(&lock);
    for (Cookie **at = &jar; *at; ) {
        Cookie *c = *at;
        if (c->expires && c->expires <= t) { *at = c->next; ck_free(c); continue; }
        at = &c->next;
        if ((c->hostonly ? strcmp(h, c->host) : !host_in(h, c->host)) || (c->secure && !https) || (script && c->httponly) || !path_in(p, c->path)) continue;
        size_t a = strlen(c->name), b = strlen(c->value);
        if (n + a + b + 4 > 16000) continue;
        char *q = realloc(o, n + a + b + 4);
        if (!q) break;
        o = q;
        n += (size_t)sprintf(o + n, "%s%s%s%s", n ? "; " : "", c->name, *c->name ? "=" : "", c->value);
    }
    LeaveCriticalSection(&lock);
    return o;
}
static long long http_date(const char *s)                     /* "Wed, 21 Oct 2025 07:28:00 GMT" and its older forms */
{
    static const char mon[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    int d = 0, m = -1, y = -1, hh = 0, mm = 0, ss = 0;
    char w[4];
    for (const char *p = s; *p; ) {
        if (*p >= '0' && *p <= '9') { int a = 0, k = 0; while (*p >= '0' && *p <= '9' && k < 6) { a = a * 10 + *p++ - '0'; k++; } if (*p == ':') { hh = a; if (sscanf(p, ":%2d:%2d", &mm, &ss) < 1) return -1; p += strspn(p, ":0123456789"); } else if (!d) d = a; else if (y < 0) y = a < 70 ? a + 2000 : a < 100 ? a + 1900 : a; continue; }
        if ((*p | 32) >= 'a' && (*p | 32) <= 'z') { int k = 0; for (; k < 3 && ((p[k] | 32) >= 'a' && (p[k] | 32) <= 'z'); k++) w[k] = (char)(p[k] | 32); w[k] = 0; if (k == 3) for (int i = 0; i < 12; i++) if (!strncmp(mon + i * 3, w, 3)) m = i; while ((*p | 32) >= 'a' && (*p | 32) <= 'z') p++; continue; }
        p++;
    }
    if (d < 1 || d > 31 || m < 0 || y < 1601 || y > 9999) return -1;
    int yy = m <= 1 ? y - 1 : y, era = yy / 400, yoe = yy - era * 400, doy = (153 * (m + (m > 1 ? -2 : 10)) + 2) / 5 + d - 1;
    long long days = (long long)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return days * 86400 + hh * 3600 + mm * 60 + ss;
}
void net_set_cookie(const char *url, const char *page, const char *line, int script)
{
    char h[300], p[1024];
    int https = starts(url, "https:");
    if (strlen(line) > 4096 || !web_url_host(url, h, sizeof h) || (page && !net_same_site(url, page))) return;
    for (const char *q = line; *q; q++) if ((unsigned char)*q < 32 && *q != '\t') return;
    int n = (int)strcspn(line, ";"), eq = (int)strcspn(line, "=");
    if (eq > n) eq = 0;
    Cookie *c = calloc(1, sizeof *c);
    if (!c) return;
    const char *v = eq || line[0] == '=' ? line + eq + 1 : line;
    int vl = (int)(line + n - v), nl = eq;
    while (nl && line[nl - 1] == ' ') nl--;
    while (vl > 0 && *v == ' ') v++, vl--;
    while (vl > 0 && v[vl - 1] == ' ') vl--;
    while (nl && *line == ' ') line++, nl--, n--;
    c->name = calloc(1, (size_t)nl + 1); c->value = calloc(1, (size_t)(vl > 0 ? vl : 0) + 1);
    c->hostonly = 1;
    njar++;
    if (!c->name || !c->value) { ck_free(c); return; }
    memcpy(c->name, line, (size_t)nl); if (vl > 0) memcpy(c->value, v, (size_t)vl);
    int maxage = 0, bad = !nl && vl <= 0;
    url_path(url, p, sizeof p);
    { char *s = strrchr(p, '/'); if (s && s != p) *s = 0; else strcpy(p, "/"); }
    for (const char *a = line + n; *a == ';'; ) {
        a++;
        while (*a == ' ') a++;
        int al = (int)strcspn(a, ";"), k = (int)strcspn(a, "=;");
        char val[300] = "";
        if (a[k] == '=') { snprintf(val, sizeof val, "%.*s", al - k - 1, a + k + 1); }
        char *t = val;
        while (*t == ' ') t++;
        size_t tl = strlen(t);
        while (tl && t[tl - 1] == ' ') t[--tl] = 0;
        if (k == 6 && starts(a, "domain") && *t) { if (*t == '.') t++; for (char *q = t; *q; q++) *q = (char)lo((unsigned char)*q); if (!host_in(h, t) || !host_in(t, site_of(h))) bad = 1; else { free(c->host); c->host = dup(t); c->hostonly = 0; } }
        else if (k == 4 && starts(a, "path") && *t == '/') snprintf(p, sizeof p, "%s", t);
        else if (k == 7 && starts(a, "expires") && !maxage) { long long e = http_date(t); if (e >= 0) c->expires = e ? e : 1; }
        else if (k == 7 && starts(a, "max-age")) { long long s = _atoi64(t); maxage = 1; c->expires = s <= 0 ? 1 : now_s() + (s < 34560000 ? s : 34560000); }
        else if (k == 6 && starts(a, "secure")) c->secure = 1;
        else if (k == 8 && starts(a, "httponly")) c->httponly = 1;
        a += al;
    }
    if (!c->host) c->host = dup(h);
    c->path = dup(p);
    if (!c->host || !c->path || bad || (c->secure && !https && !net_is_local(url)) || (script && c->httponly) || (starts(c->name, "__Secure-") && !(c->secure && https)) || (starts(c->name, "__Host-") && !(c->secure && https && c->hostonly && !strcmp(c->path, "/")))) { ck_free(c); return; }
    EnterCriticalSection(&lock);
    for (Cookie **q = &jar; *q; ) { Cookie *o = *q; if (!strcmp(o->name, c->name) && !strcmp(o->host, c->host) && !strcmp(o->path, c->path)) { if (script && o->httponly) { LeaveCriticalSection(&lock); ck_free(c); return; } *q = o->next; ck_free(o); } else q = &o->next; }
    if (c->expires && c->expires <= now_s()) ck_free(c);
    else { c->next = jar; jar = c; int k = 0; for (Cookie **q = &jar; *q; ) { if (++k > 1500) { Cookie *o = *q; *q = o->next; ck_free(o); } else q = &(*q)->next; } }
    LeaveCriticalSection(&lock);
}

/* ==== the cache: style sheets, scripts and pictures a server allows to keep =========================== */
typedef struct Kept { struct Kept *next; char *url, *type, *head, *data; int len; long long until; } Kept;
static Kept *kept;
static size_t kept_size;
static void kept_free(Kept *k) { kept_size -= (size_t)k->len; free(k->url); free(k->type); free(k->head); free(k->data); free(k); }
static int cache_get(Job *j)
{
    int hit = 0;
    EnterCriticalSection(&lock);
    for (Kept **at = &kept; *at; at = &(*at)->next) if (!strcmp((*at)->url, j->url)) {
        Kept *k = *at;
        *at = k->next;
        if (k->until < now_s() || j->fresh) { kept_free(k); break; }
        k->next = kept; kept = k;                              /* the ones used last stay longest */
        j->data = malloc((size_t)k->len + 1);
        if (j->data) { memcpy(j->data, k->data, (size_t)k->len + 1); j->len = k->len; j->status = 200; j->type = dup(k->type); j->rhead = dup(k->head); j->final_url = dup(j->url); j->cached = hit = 1; }
        break;
    }
    LeaveCriticalSection(&lock);
    return hit;
}
static int header(const char *h, const char *name, char *o, int cap)
{
    size_t n = strlen(name);
    for (const char *l = h; l && *l; ) {
        const char *e = strstr(l, "\r\n");
        int k = e ? (int)(e - l) : (int)strlen(l);
        if (starts(l, name) && l[n] == ':') { l += n + 1; k -= (int)n + 1; while (k > 0 && *l == ' ') l++, k--; snprintf(o, (size_t)cap, "%.*s", k > 0 ? k : 0, l); return 1; }
        l = e ? e + 2 : NULL;
    }
    return 0;
}
static void cache_put(const Job *j)
{
    char cc[300] = "", v[200], *m;
    long long until = 0;
    if (j->status != 200 || j->len > CACHE_MAX / 4 || (j->kind != WEB_CSS && j->kind != WEB_SCRIPT && j->kind != WEB_IMAGE) || strcmp(j->method, "GET") || (j->final_url && strcmp(j->final_url, j->url))) return;
    header(j->rhead, "cache-control", cc, sizeof cc);
    for (char *c = cc; *c; c++) *c = (char)lo((unsigned char)*c);
    if (strstr(cc, "no-store") || strstr(cc, "no-cache")) return;
    if (header(j->rhead, "vary", v, sizeof v) && !same(v, "accept-encoding") && !same(v, "origin")) return;
    if ((m = strstr(cc, "max-age="))) until = _atoi64(m + 8); else if (header(j->rhead, "expires", v, sizeof v)) until = http_date(v) - now_s(); else until = 300;
    if (until <= 0) return;
    Kept *k = calloc(1, sizeof *k);
    if (!k) return;
    k->url = dup(j->url); k->type = dup(j->type ? j->type : ""); k->head = dup(j->rhead ? j->rhead : ""); k->data = malloc((size_t)j->len + 1); k->len = j->len; k->until = now_s() + (until > 864000 ? 864000 : until);
    EnterCriticalSection(&lock);
    kept_size += (size_t)k->len;
    if (!k->url || !k->type || !k->head || !k->data) kept_free(k);
    else {
        memcpy(k->data, j->data ? j->data : "", (size_t)j->len); k->data[j->len] = 0;
        for (Kept **at = &kept; *at; at = &(*at)->next) if (!strcmp((*at)->url, k->url)) { Kept *o = *at; *at = o->next; kept_free(o); break; }
        k->next = kept; kept = k;
        size_t sum = 0;
        for (Kept **at = &kept; *at; ) { sum += (size_t)(*at)->len; if (sum > CACHE_MAX) { Kept *o = *at; *at = o->next; kept_free(o); } else at = &(*at)->next; }
    }
    LeaveCriticalSection(&lock);
}

/* ==== one request ======================================================================================== */
static WCHAR *wide(const char *s) { int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0); WCHAR *w = malloc((size_t)n * 2 + 2); if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n); return w; }
static char *narrow(const WCHAR *w) { int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL); char *s = malloc((size_t)n + 1); if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL); return s; }
static void CALLBACK on_status(HINTERNET h, DWORD_PTR ctx, DWORD what, LPVOID info, DWORD n) { (void)h; if (what == WINHTTP_CALLBACK_STATUS_SECURE_FAILURE && ctx && info && n >= 4) ((Job *)ctx)->secure_flags |= (int)*(DWORD *)info; }
static const char *type_of_name(const char *u)
{
    static const char *const t[][2] = { { ".html", "text/html" }, { ".htm", "text/html" }, { ".xhtml", "text/html" }, { ".css", "text/css" }, { ".js", "text/javascript" }, { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" }, { ".bmp", "image/bmp" }, { ".svg", "image/svg+xml" }, { ".txt", "text/plain" }, { ".log", "text/plain" }, { ".md", "text/plain" }, { ".json", "text/plain" }, { ".xml", "text/plain" }, { ".ini", "text/plain" }, { ".csv", "text/plain" }, { ".c", "text/plain" }, { ".h", "text/plain" }, { ".py", "text/plain" } };
    int n = (int)strcspn(u, "?#");
    for (int i = 0; i < (int)(sizeof t / sizeof *t); i++) { int k = (int)strlen(t[i][0]); if (n > k && !_strnicmp(u + n - k, t[i][0], (size_t)k)) return t[i][1]; }
    return "application/octet-stream";
}
static void read_file(Job *j)                                 /* file:///c:/dir/page.html */
{
    char p[1024];
    const char *s = j->url + 5;
    int k = 0;
    while (*s == '/') s++;
    for (; *s && *s != '?' && *s != '#' && k < 1000; s++) { unsigned v; if (*s == '%' && s[1] && s[2] && sscanf(s + 1, "%2x", &v) == 1) { p[k++] = (char)v; s += 2; } else p[k++] = *s == '/' ? '\\' : *s; }
    p[k] = 0;
    j->err = NE_FILE; j->final_url = dup(j->url);
    if (strlen(p) != (size_t)k || p[1] != ':') return;         /* only drives: no \\server\share, no \\.\device */
    WCHAR *w = wide(p);
    HANDLE f = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    free(w);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    DWORD got = 0;
    if (GetFileType(f) == FILE_TYPE_DISK && GetFileSizeEx(f, &sz) && sz.QuadPart <= MAX_DOC && (j->data = malloc((size_t)sz.QuadPart + 1)) && ReadFile(f, j->data, (DWORD)sz.QuadPart, &got, NULL)) { j->len = (int)got; j->data[got] = 0; j->status = 200; j->err = 0; j->type = dup(type_of_name(j->url)); }
    CloseHandle(f);
}
static int displayable(const char *t) { return !*t || starts(t, "text/") || starts(t, "image/") || starts(t, "application/xhtml") || starts(t, "application/xml") || starts(t, "application/json") || starts(t, "application/javascript"); }
static int error_kind(DWORD e)
{
    switch (e) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED: return NE_NAME;
    case ERROR_WINHTTP_CANNOT_CONNECT: case ERROR_WINHTTP_CONNECTION_ERROR: return NE_CONNECT;
    case ERROR_WINHTTP_TIMEOUT: return NE_TIMEOUT;
    case ERROR_WINHTTP_SECURE_FAILURE: return NE_CERT;
    }
    return NE_FAILED;
}
static void http(Job *j, int me)
{
    char *url = dup(j->url), *method = dup(j->method ? j->method : "GET");
    int with_body = j->body_len > 0, custom = 0;
    if (j->headers) for (const char *l = j->headers; *l; ) { const char *e = strstr(l, "\r\n"); if (!starts(l, "origin:") && !starts(l, "content-type:") && !starts(l, "accept:")) custom = 1; l = e ? e + 2 : l + strlen(l); }
    for (int hop = 0; url && method; hop++) {
        if (hop > 12) { j->err = NE_LOOP; break; }
        if (j->kind != WEB_DOC && j->page_url && starts(j->page_url, "https:") && !starts(url, "https:")) { j->err = NE_INSECURE; break; }
        WCHAR *wu = wide(url), host[300], *path = NULL;
        URL_COMPONENTS uc;
        ZeroMemory(&uc, sizeof uc);
        uc.dwStructSize = sizeof uc; uc.lpszHostName = host; uc.dwHostNameLength = 300; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
        HINTERNET c = NULL, r = NULL;
        DWORD e = 0;
        if (!wu || !WinHttpCrackUrl(wu, 0, 0, &uc)) { free(wu); j->err = NE_FAILED; j->winerr = (int)GetLastError(); break; }
        path = uc.lpszUrlPath ? _wcsdup(uc.lpszUrlPath) : _wcsdup(L"/");       /* (runs to the end: with the query; the fragment goes) */
        if (path) { WCHAR *h = wcschr(path, L'#'); if (h) *h = 0; }
        if (path && path[0] != L'/') { WCHAR *q = malloc((wcslen(path) + 2) * 2); if (q) { q[0] = L'/'; wcscpy(q + 1, path); } free(path); path = q; }
        WCHAR *wm = wide(method);
        int https = uc.nScheme == INTERNET_SCHEME_HTTPS;
        if (path && wm) c = WinHttpConnect(session, host, uc.nPort, 0);
        if (c) r = WinHttpOpenRequest(c, wm, path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
        free(wm); free(path); free(wu);
        if (!r) { e = GetLastError(); if (c) WinHttpCloseHandle(c); j->err = NE_FAILED; j->winerr = (int)e; break; }
        DWORD v = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &v, 4);
        v = WINHTTP_DISABLE_COOKIES;
        WinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &v, 4);
        DWORD_PTR ctx = (DWORD_PTR)j;
        WinHttpSetOption(r, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof ctx);
        /* what goes along: accept, referer (only the site for other sites), cookies, "do not sell or share" */
        char *hb = malloc(40000 + (j->headers ? strlen(j->headers) : 0));
        int k = 0;
        char ref[1100] = "";
        if (!hb) { WinHttpCloseHandle(r); WinHttpCloseHandle(c); j->err = NE_FAILED; break; }
        if (j->referrer && !(starts(j->referrer, "https:") && !https)) { if (web_same_origin(j->referrer, url)) snprintf(ref, sizeof ref, "%.*s", (int)strcspn(j->referrer, "#") < 1000 ? (int)strcspn(j->referrer, "#") : 0, j->referrer); else { web_url_origin(j->referrer, ref, 1000); strcat(ref, "/"); } }
        k += sprintf(hb + k, "Accept: %s\r\nAccept-Language: en-US,en;q=0.8\r\nSec-GPC: 1\r\nDNT: 1\r\n", j->kind == WEB_DOC ? "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8" : j->kind == WEB_CSS ? "text/css,*/*;q=0.1" : j->kind == WEB_IMAGE ? "image/png,image/jpeg,image/svg+xml,image/gif,*/*;q=0.5" : "*/*");
        if (ref[0] && ref[0] != '/') k += sprintf(hb + k, "Referer: %s\r\n", ref);
        if (j->fresh) k += sprintf(hb + k, "Cache-Control: no-cache\r\n");
        const char *first = j->kind == WEB_DOC ? NULL : j->page_url;
        /* a form another site sends here gets no cookies: it could act in the person's name */
        int forged = j->kind == WEB_DOC && strcmp(method, "GET") && j->page_url && starts(j->page_url, "http") && !net_same_site(j->page_url, url);
        if (j->cred && !forged) { char *ck = net_cookies(url, first, 0); if (ck) { k += sprintf(hb + k, "Cookie: %s\r\n", ck); free(ck); } }
        if (with_body && j->ctype) k += sprintf(hb + k, "Content-Type: %.500s\r\n", j->ctype);
        if (j->headers) k += sprintf(hb + k, "%s", j->headers);
        WCHAR *wh = wide(hb);
        free(hb);
        j->secure_flags = 0;
        BOOL ok = wh && WinHttpSendRequest(r, wh, (DWORD)-1, with_body ? j->body : WINHTTP_NO_REQUEST_DATA, with_body ? (DWORD)j->body_len : 0, with_body ? (DWORD)j->body_len : 0, ctx) && WinHttpReceiveResponse(r, NULL);
        e = ok ? 0 : GetLastError();
        free(wh);
        if (!ok) { WinHttpCloseHandle(r); WinHttpCloseHandle(c); j->err = error_kind(e); j->winerr = (int)e;
            if (j->upgraded && j->kind == WEB_DOC && https && e != ERROR_WINHTTP_NAME_NOT_RESOLVED) { j->err = NE_INSECURE; memmove(url + 4, url + 5, strlen(url + 5) + 1); }      /* only http there: the person decides */
            free(j->final_url); j->final_url = url; url = NULL;
            break;
        }
        DWORD st = 0, n = 4;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &st, &n, NULL);
        n = 0;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, NULL, NULL, &n, NULL);
        WCHAR *raw = n && n < 600000 ? calloc(1, n + 2) : NULL;
        char *hd = NULL;
        if (raw && WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, NULL, raw, &n, NULL)) hd = narrow(raw);
        free(raw);
        if (!hd) hd = calloc(1, 1);
        if (hd) { char *nl = strstr(hd, "\r\n"); if (nl) memmove(hd, nl + 2, strlen(nl + 2) + 1); }
        if (hd && j->cred) for (const char *l = hd; l && *l; ) { const char *x = strstr(l, "\r\n"); int ll = x ? (int)(x - l) : (int)strlen(l); if (starts(l, "set-cookie:") && ll < 4200) { char t[4300]; snprintf(t, sizeof t, "%.*s", ll - 11, l + 11); net_set_cookie(url, first, t, 0); } l = x ? x + 2 : NULL; }
        char loc[WEB_URL_MAX], nu[WEB_URL_MAX];
        if (hd && (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) && header(hd, "location", loc, sizeof loc)) {
            int good = web_url_join(url, loc, nu, sizeof nu) && (starts(nu, "http://") || starts(nu, "https://"));
            int down = good && https && !starts(nu, "https:") && !j->allow_http, cross = good && !web_same_origin(url, nu);
            free(hd); WinHttpCloseHandle(r); WinHttpCloseHandle(c);
            if (!good) { j->err = NE_SCHEME; break; }
            if (cross && j->kind == WEB_XHR && custom) { j->err = NE_FAILED; break; }
            if (down) {                                        /* first whether the other place has https after all */
                char s[WEB_URL_MAX];
                if (j->kind != WEB_DOC || snprintf(s, sizeof s, "https://%s", nu + 7) >= (int)sizeof s) { j->err = NE_INSECURE; break; }
                if (!strcmp(s, url)) { j->err = NE_INSECURE; free(j->final_url); j->final_url = dup(nu); break; }      /* it sends us back and forth */
                strcpy(nu, s); j->upgraded = 1;
            }
            if (!strchr(nu, '#') && strchr(url, '#') && strlen(nu) + strlen(strchr(url, '#')) < sizeof nu) strcat(nu, strchr(url, '#'));
            if (st == 303 || ((st == 301 || st == 302) && !strcmp(method, "POST"))) { if (strcmp(method, "HEAD")) { free(method); method = dup("GET"); } with_body = 0; }
            free(url); url = dup(nu);
            continue;
        }
        char ty[300] = "", cd[60] = "";
        if (hd) { header(hd, "content-type", ty, sizeof ty); header(hd, "content-disposition", cd, sizeof cd); }
        free(j->final_url); free(j->type); free(j->rhead);
        j->final_url = url; url = NULL; j->type = dup(ty); j->rhead = hd;
        v = 0; n = 4;
        if (WinHttpQueryOption(r, WINHTTP_OPTION_HTTP_PROTOCOL_USED, &v, &n)) j->http2 = v & 1;
        if (j->kind == WEB_DOC && !j->save && (starts(cd, "attachment") || !displayable(ty))) { j->download = 1; j->status = (int)st; WinHttpCloseHandle(r); WinHttpCloseHandle(c); break; }
        /* the body */
        HANDLE f = INVALID_HANDLE_VALUE;
        if (j->save && st == 200) f = CreateFileW(j->save, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        int cap = 0, max = j->kind == WEB_DOC ? MAX_DOC : MAX_PART;
        for (;;) {
            if (stopped[me]) { j->err = NE_STOPPED; break; }
            if (j->len + 65536 + 1 > cap) { if (j->save) j->len = 0; cap = cap ? (cap < max ? cap * 2 : cap + (8 << 20)) : 131073; char *q = realloc(j->data, (size_t)cap); if (!q) { j->err = NE_TOOBIG; break; } j->data = q; }
            DWORD got = 0, put;
            if (!WinHttpReadData(r, j->data + j->len, 65536, &got)) { e = GetLastError(); j->winerr = (int)e; j->err = error_kind(e); break; }
            if (!got) break;
            if (j->save) { if (f == INVALID_HANDLE_VALUE || !WriteFile(f, j->data, got, &put, NULL) || put != got) { j->err = NE_FILE; break; } j->body_len += (int)got; continue; }
            j->len += (int)got;
            if (j->len > max) { j->err = NE_TOOBIG; break; }
        }
        if (f != INVALID_HANDLE_VALUE) { CloseHandle(f); if (j->err) DeleteFileW(j->save); } else if (j->save && !j->err) j->err = NE_FILE;
        if (j->data) j->data[j->len] = 0;
        if (j->err && j->err != NE_STOPPED && j->kind == WEB_DOC && j->len > 0 && !j->save && j->err != NE_TOOBIG) j->err = 0;      /* what came of a page is better than nothing */
        if (!j->err) j->status = (int)st;
        WinHttpCloseHandle(r); WinHttpCloseHandle(c);
        break;
    }
    if (!j->final_url) { j->final_url = url; url = NULL; }
    free(url); free(method);
    if (!j->final_url) j->final_url = dup(j->url);
}
static DWORD WINAPI worker(void *p)
{
    int me = (int)(INT_PTR)p;
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        EnterCriticalSection(&lock);
        Job *j = queue;
        if (j) { queue = j->next; j->next = NULL; running[me] = j->serial; stopped[me] = 0; if (queue) ReleaseSemaphore(wake, 1, NULL); }
        LeaveCriticalSection(&lock);
        if (!j) continue;
        int part = j->kind == WEB_CSS || j->kind == WEB_SCRIPT || j->kind == WEB_IMAGE;
        if (starts(j->url, "file:")) read_file(j);
        else if (!starts(j->url, "http:") && !starts(j->url, "https:")) { j->err = NE_SCHEME; j->final_url = dup(j->url); }
        else if (!(part && cache_get(j))) { http(j, me); if (part && !j->err) cache_put(j); }
        EnterCriticalSection(&lock);
        running[me] = 0;
        LeaveCriticalSection(&lock);
        if (!PostMessageW(to, to_msg, 0, (LPARAM)j)) net_free(j);
    }
    return 0;
}

Job *net_job(int kind, const char *url) { Job *j = calloc(1, sizeof *j); if (j) { j->kind = kind; j->url = dup(url); j->method = dup("GET"); j->cred = 1; } return j; }
void net_send(Job *j)
{
    if (!j) return;
    EnterCriticalSection(&lock);
    Job **at = &queue;
    if (j->kind == WEB_DOC) { j->next = queue; queue = j; }
    else { while (*at && !(j->kind != WEB_IMAGE && (*at)->kind == WEB_IMAGE)) at = &(*at)->next; j->next = *at; *at = j; }      /* pictures last */
    LeaveCriticalSection(&lock);
    ReleaseSemaphore(wake, 1, NULL);
}
void net_free(Job *j)
{
    if (!j) return;
    free(j->url); free(j->method); free(j->headers); free(j->ctype); free(j->referrer); free(j->page_url); free(j->body); free(j->save); free(j->final_url); free(j->type); free(j->rhead); free(j->data);
    free(j);
}
void net_cancel(LONG serial)
{
    if (!serial) return;
    EnterCriticalSection(&lock);
    for (Job **at = &queue; *at; ) if ((*at)->serial == serial) { Job *j = *at; *at = j->next; net_free(j); } else at = &(*at)->next;
    for (int i = 0; i < THREADS; i++) if (running[i] == serial) stopped[i] = 1;
    LeaveCriticalSection(&lock);
}
void net_start(HWND notify, UINT msg)
{
    to = notify; to_msg = msg;
    InitializeCriticalSection(&lock);
    wake = CreateSemaphoreW(NULL, 0, 100000, NULL);
    session = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) Dimensions/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session) {
        DWORD v = 1;                                          /* HTTP/2 */
        WinHttpSetOption(session, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &v, 4);
        v = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &v, 4);
        WinHttpSetTimeouts(session, 15000, 15000, 30000, 30000);
        WinHttpSetStatusCallback(session, on_status, WINHTTP_CALLBACK_FLAG_SECURE_FAILURE, 0);
    }
    for (int i = 0; i < THREADS; i++) { HANDLE t = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL); if (t) CloseHandle(t); }
}
