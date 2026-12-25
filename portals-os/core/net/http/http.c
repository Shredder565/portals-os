/*
 * http.c - the HTTP/1.1 client (see http.h).
 */
#include "conn.h"

const x509_store *(*http_roots)(void);

const char *http_error_name(int e)
{
    switch (e) {
    case 0: return "ok";
    case HTTP_E_RESOLVE: return "name not resolved"; case HTTP_E_CONNECT: return "cannot connect";
    case HTTP_E_TIMEOUT: return "timeout"; case HTTP_E_TLS: return "TLS handshake failed";
    case HTTP_E_CERT: return "server certificate refused"; case HTTP_E_PROTOCOL: return "invalid server response";
    case HTTP_E_REDIRECTS: return "too many redirects"; case HTTP_E_CLOSED: return "connection closed";
    case HTTP_E_URL: return "invalid URL"; case HTTP_E_NOMEM: return "out of memory";
    case HTTP_E_DECODE: return "content decoding failed"; case HTTP_E_SEND: return "send failed";
    case HTTP_E_CANCELLED: return "cancelled";
    }
    return "?";
}

static char *dupn(const char *s, size_t n) { char *d = tls_alloc(n + 1); if (d) { memcpy(d, s, n); d[n] = 0; } return d; }
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int ieq(const char *a, const char *b) { while (*a && lc((u8)*a) == lc((u8)*b)) a++, b++; return !*a && !*b; }
static int ieqn(const char *a, const char *b, size_t n) { for (size_t i = 0; i < n; i++) if (lc((u8)a[i]) != lc((u8)b[i])) return 0; return 1; }

/* ---- URLs --------------------------------------------------------------------------------- */
int http_parse_url(const char *url, http_url *u)
{
    memset(u, 0, sizeof *u);
    const char *p = url, *colon = NULL;
    while (*p == ' ') p++;
    for (const char *q = p; *q && *q != '/'; q++) if (q[0] == ':' && q[1] == '/' && q[2] == '/') { colon = q; break; }
    if (!colon || colon - p >= (long)sizeof u->scheme) return -1;
    for (int i = 0; p + i < colon; i++) u->scheme[i] = (char)lc((u8)p[i]);
    if (!strcmp(u->scheme, "https")) { u->secure = 1; u->port = 443; }
    else if (!strcmp(u->scheme, "http")) u->port = 80;
    else return -1;
    p = colon + 3;
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    const char *at = NULL;
    for (const char *q = p; q < end; q++) if (*q == '@') at = q;
    if (at) {                                    /* user:pass@ */
        const char *c2 = p;
        while (c2 < at && *c2 != ':') c2++;
        size_t ul = (size_t)(c2 - p) < sizeof u->user - 1 ? (size_t)(c2 - p) : sizeof u->user - 1;
        memcpy(u->user, p, ul);
        if (c2 < at) { size_t pl = (size_t)(at - c2 - 1) < sizeof u->pass - 1 ? (size_t)(at - c2 - 1) : sizeof u->pass - 1; memcpy(u->pass, c2 + 1, pl); }
        p = at + 1;
    }
    const char *hs = p, *he, *portp = NULL;
    if (*p == '[') {                             /* [IPv6] */
        const char *rb = p;
        while (rb < end && *rb != ']') rb++;
        if (rb >= end) return -1;
        hs = p + 1; he = rb;
        if (rb + 1 < end && rb[1] == ':') portp = rb + 2;
    } else {
        he = p;
        while (he < end && *he != ':') he++;
        if (he < end) portp = he + 1;
    }
    if (he <= hs || (size_t)(he - hs) >= sizeof u->host) return -1;
    memcpy(u->host, hs, (size_t)(he - hs));
    if (portp) {
        u32 v = 0;
        const char *q = portp;
        while (q < end && *q >= '0' && *q <= '9') { v = v * 10 + (u32)(*q - '0'); q++; if (v > 65535) return -1; }
        if (q != end || !v) return -1;
        u->port = (u16)v;
        u->port_given = 1;
    }
    const char *path = end, *pe = path;
    while (*pe && *pe != '#') pe++;
    size_t pl = (size_t)(pe - path);
    u->path = tls_alloc(pl + 2);
    if (!u->path) return -1;
    size_t o = 0;
    if (!pl || *path == '?') u->path[o++] = '/';
    for (size_t i = 0; i < pl; i++) u->path[o++] = path[i] == ' ' ? '+' : path[i];   /* (spaces are not legal; be lenient) */
    u->path[o] = 0;
    return 0;
}
void http_url_free(http_url *u) { tls_free(u->path); u->path = NULL; }

/* ---- requests ------------------------------------------------------------------------------ */
#define MAX_HEADERS 256
struct http_req {
    char method[16];
    http_url url;
    char *url_text;
    char *extra;                                  /* the program's header lines */
    hconn *conn;
    h2stream *stream;                             /* HTTP/2 */
    int keep, got_any, reused, h2, wanted_cert;   /* keep: the connection can take another request when the body is read */
    int tls_err, cert_err, have_info;             /* of the last connection, which may be somebody else's by now */
    tls_info info;
    u8 *certs; size_t certs_n;
    /* response */
    int status, redirects;
    char version[16], *reason;
    char *raw;                                    /* status line + headers */
    char *hcopy;                                  /* parsed: names and values */
    const char *hname[MAX_HEADERS], *hval[MAX_HEADERS];
    int nh;
    /* body */
    u8 *rbuf; size_t r_off, r_n;                  /* plaintext read ahead (after the headers) */
    int no_body, chunked, chunk_state;            /* chunk_state: 0 size line, 1 data, 2 CRLF after data, 3 trailers done */
    s64 clen, left, chunk_left;
    int body_done;
    inflater *z;
    u8 dbuf[16384]; size_t d_off, d_n;            /* decoded bytes ready */
    int err;
    http_opts opts;
};
#define RBUF_CAP 16384

http_req *http_req_new(const char *method, const char *url)
{
    http_req *r = tls_alloc(sizeof *r);
    if (!r) return NULL;
    memset(r, 0, sizeof *r);
    size_t ml = strlen(method && *method ? method : "GET");
    if (ml >= sizeof r->method) ml = sizeof r->method - 1;
    memcpy(r->method, method && *method ? method : "GET", ml);
    if (http_parse_url(url, &r->url)) { tls_free(r); return NULL; }
    r->url_text = dupn(url, strlen(url));
    r->rbuf = tls_alloc(RBUF_CAP);
    r->clen = -1;
    return r;
}

int http_add_headers(http_req *r, const char *lines)
{
    size_t old = r->extra ? strlen(r->extra) : 0, add = strlen(lines);
    char *n = tls_realloc(r->extra, old + add + 3);
    if (!n) return HTTP_E_NOMEM;
    memcpy(n + old, lines, add);
    size_t t = old + add;
    if (add && !(add >= 2 && lines[add - 2] == '\r' && lines[add - 1] == '\n')) { n[t++] = '\r'; n[t++] = '\n'; }
    n[t] = 0;
    r->extra = n;
    return 0;
}

static int has_header(const char *extra, const char *name)
{
    size_t nl = strlen(name);
    for (const char *p = extra; p && *p; ) {
        if (ieqn(p, name, nl) && p[nl] == ':') return 1;
        const char *e = strstr(p, "\r\n");
        p = e ? e + 2 : NULL;
    }
    return 0;
}

static void drop_header(char *extra, const char *name)
{
    size_t nl = strlen(name);
    for (char *p = extra; p && *p; ) {
        char *e = strstr(p, "\r\n");
        if (!e) return;
        if (ieqn(p, name, nl) && p[nl] == ':') { memmove(p, e + 2, strlen(e + 2) + 1); continue; }
        p = e + 2;
    }
}

/* read ahead into rbuf */
static int fill(http_req *r)
{
    if (r->r_off && r->r_n) memmove(r->rbuf, r->rbuf + r->r_off, r->r_n);
    r->r_off = 0;
    if (r->r_n == RBUF_CAP) return HTTP_E_PROTOCOL;
    if (r->opts.cancel && *r->opts.cancel) return HTTP_E_CANCELLED;
    int n = conn_read(r->conn, r->rbuf + r->r_n, RBUF_CAP - r->r_n);
    if (n > 0) { r->r_n += (size_t)n; r->got_any = 1; }
    return n;
}
/* the response is complete, or nobody wants it any more */
static void let_go(http_req *r, int complete)
{
    hconn *c = r->conn;
    if (!c) return;
    if (r->stream) { h2_end(r->stream); r->stream = NULL; }
    int again = c->h2 ? h2_usable(c->h2) : complete && r->keep && !r->r_n;      /* (what the server sent too much belongs to nobody) */
    r->conn = NULL;
    conn_put(c, again && !r->opts.no_reuse);
}
/* what programs may still ask when the connection has gone back */
static void remember(http_req *r)
{
    hconn *c = r->conn;
    tls_free(r->certs); r->certs = NULL; r->certs_n = 0;
    r->tls_err = c->tls_err; r->cert_err = c->cert_err; r->have_info = c->have_info; r->info = c->info;
    if (c->certs && (r->certs = tls_alloc(c->certs_n)) != NULL) { memcpy(r->certs, c->certs, c->certs_n); r->certs_n = c->certs_n; }
    r->h2 = c->h2 != NULL;
    r->wanted_cert = c->info.cert_requested == 1;
}

static void reset_response(http_req *r)
{
    tls_free(r->raw); r->raw = NULL;
    tls_free(r->hcopy); r->hcopy = NULL;
    r->nh = 0; r->status = 0; r->reason = NULL;
    r->r_off = r->r_n = 0;
    r->no_body = r->chunked = r->chunk_state = 0;
    r->clen = -1; r->left = 0; r->chunk_left = 0; r->body_done = 0;
    if (r->z) { inflate_free(r->z); r->z = NULL; }
    r->d_off = r->d_n = 0;
}

static int read_headers(http_req *r)
{
    size_t cap = 4096, n = 0;
    char *h;
    if (r->stream) {
        int e = h2_head(r->stream, &h);
        if (e) return e;
        n = strlen(h);
        goto got;
    }
    if (!(h = tls_alloc(cap))) return HTTP_E_NOMEM;
    for (;;) {
        if (r->r_n == 0) {
            int f = fill(r);
            if (f < 0) { tls_free(h); return f; }
            if (f == 0) { tls_free(h); return n ? HTTP_E_PROTOCOL : HTTP_E_CLOSED; }
        }
        while (r->r_n) {
            if (n + 2 > cap) {
                if (cap >= 65536) { tls_free(h); return HTTP_E_PROTOCOL; }
                cap *= 2;
                char *nh = tls_realloc(h, cap);
                if (!nh) { tls_free(h); return HTTP_E_NOMEM; }
                h = nh;
            }
            h[n++] = (char)r->rbuf[r->r_off++];
            r->r_n--;
            if (n >= 4 && !memcmp(h + n - 4, "\r\n\r\n", 4)) goto got;
            if (n >= 2 && !memcmp(h + n - 2, "\n\n", 2)) goto got;   /* bare LF servers */
        }
    }
got:
    h[n] = 0;
    /* skip 1xx interim responses */
    if (n > 12 && !memcmp(h, "HTTP/1.", 7) && h[9] == '1') { tls_free(h); return read_headers(r); }      /* (101 never comes: we do not ask for an upgrade) */
    r->raw = h;
    if (n < 12 || memcmp(h, "HTTP/", 5)) return HTTP_E_PROTOCOL;
    r->hcopy = dupn(h, n);
    char *p = r->hcopy, *sp = strchr(p, ' ');
    if (!sp) return HTTP_E_PROTOCOL;
    *sp = 0;
    size_t vl = strlen(p) < sizeof r->version - 1 ? strlen(p) : sizeof r->version - 1;
    memcpy(r->version, p, vl); r->version[vl] = 0;
    p = sp + 1;
    int st = 0;
    for (int i = 0; i < 3; i++) { if (p[i] < '0' || p[i] > '9') return HTTP_E_PROTOCOL; st = st * 10 + (p[i] - '0'); }
    r->status = st;
    p += 3;
    if (*p == ' ') p++;
    r->reason = p;
    char *e = p;
    while (*e && *e != '\r' && *e != '\n') e++;
    char *line = *e == '\r' ? e + 2 : e + 1;
    *e = 0;
    while (*line && *line != '\r' && *line != '\n' && r->nh < MAX_HEADERS) {
        char *le = line;
        while (*le && *le != '\r' && *le != '\n') le++;
        char *next = *le == '\r' ? le + 2 : *le ? le + 1 : le;
        *le = 0;
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = 0;
            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            char *ve = v + strlen(v);
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) *--ve = 0;
            r->hname[r->nh] = line; r->hval[r->nh] = v; r->nh++;
        }
        line = next;
    }
    return 0;
}

const char *http_header(const http_req *r, const char *name, int index)
{
    for (int i = 0; i < r->nh; i++) if (ieq(r->hname[i], name) && index-- == 0) return r->hval[i];
    return NULL;
}
int http_header_count(const http_req *r) { return r->nh; }
const char *http_header_at(const http_req *r, int i, const char **value) { if (i < 0 || i >= r->nh) return NULL; if (value) *value = r->hval[i]; return r->hname[i]; }

static int token_in(const char *v, const char *tok)        /* "gzip, deflate" contains tok */
{
    size_t tl = strlen(tok);
    for (const char *p = v; p && *p; ) {
        while (*p == ' ' || *p == ',') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ' && *e != ';') e++;
        if ((size_t)(e - p) == tl && ieqn(p, tok, tl)) return 1;
        p = strchr(e, ',');
    }
    return 0;
}

/* ---- raw body: Content-Length, chunked or until close ---- */
static int raw_piece(http_req *r, u8 *out, int max)
{
    for (;;) {
        if (r->body_done) return 0;
        if (r->stream) {
            int k = h2_read(r->stream, out, max);
            if (!k) r->body_done = 1;
            return k;
        }
        if (!r->conn) return HTTP_E_CLOSED;
        if (!r->chunked) {
            if (r->clen >= 0 && r->left == 0) { r->body_done = 1; return 0; }
            if (!r->r_n) {
                int f = fill(r);
                if (f < 0) return f;
                if (f == 0) { r->body_done = 1; return r->clen >= 0 && r->left ? HTTP_E_CLOSED : 0; }
            }
            size_t k = r->r_n < (size_t)max ? r->r_n : (size_t)max;
            if (r->clen >= 0 && (s64)k > r->left) k = (size_t)r->left;
            memcpy(out, r->rbuf + r->r_off, k);
            r->r_off += k; r->r_n -= k;
            if (r->clen >= 0) r->left -= (s64)k;
            return (int)k;
        }
        /* chunked */
        if (r->chunk_state == 1) {
            if (!r->r_n) { int f = fill(r); if (f < 0) return f; if (f == 0) return HTTP_E_CLOSED; }
            size_t k = r->r_n < (size_t)max ? r->r_n : (size_t)max;
            if ((s64)k > r->chunk_left) k = (size_t)r->chunk_left;
            memcpy(out, r->rbuf + r->r_off, k);
            r->r_off += k; r->r_n -= k; r->chunk_left -= (s64)k;
            if (!r->chunk_left) r->chunk_state = 2;
            return (int)k;
        }
        /* a line: chunk size, the CRLF after data, or trailers */
        char line[256];
        size_t ln = 0;
        for (;;) {
            if (!r->r_n) { int f = fill(r); if (f < 0) return f; if (f == 0) return HTTP_E_CLOSED; }
            char ch = (char)r->rbuf[r->r_off++];
            r->r_n--;
            if (ch == '\n') break;
            if (ln < sizeof line - 1) line[ln++] = ch;
        }
        while (ln && line[ln - 1] == '\r') ln--;
        line[ln] = 0;
        if (r->chunk_state == 2) { if (ln) return HTTP_E_PROTOCOL; r->chunk_state = 0; continue; }
        if (r->chunk_state == 3) { if (!ln) { r->body_done = 1; return 0; } continue; }   /* trailer lines */
        s64 v = 0;
        int digits = 0;
        for (char *p = line; *p && *p != ';' && *p != ' '; p++) {
            int d = *p >= '0' && *p <= '9' ? *p - '0' : lc((u8)*p) >= 'a' && lc((u8)*p) <= 'f' ? lc((u8)*p) - 'a' + 10 : -1;
            if (d < 0 || v > (1ll << 40)) return HTTP_E_PROTOCOL;
            v = v * 16 + d; digits++;
        }
        if (!digits) return HTTP_E_PROTOCOL;
        if (v == 0) { r->chunk_state = 3; continue; }
        r->chunk_left = v; r->chunk_state = 1;
    }
}

static int raw_body(http_req *r, u8 *out, int max)
{
    int k = raw_piece(r, out, max);
    if (r->clen >= 0 && !r->left && !r->stream && !r->chunked) r->body_done = 1;       /* (known with the last byte: do not make the connection wait) */
    if (r->body_done || k < 0) let_go(r, k >= 0);
    return k;
}
static int pull_body(void *ctx, u8 *buf, int max) { return raw_body(ctx, buf, max); }

static int start_body(http_req *r)
{
    const char *te = http_header(r, "Transfer-Encoding", 0), *cl = http_header(r, "Content-Length", 0);
    r->no_body = !strcmp(r->method, "HEAD") || r->status == 204 || r->status == 304 || (r->status >= 100 && r->status < 200);
    const char *cn = http_header(r, "Connection", 0);
    r->keep = !strcmp(r->version, "HTTP/1.1") ? !(cn && token_in(cn, "close")) : cn && token_in(cn, "keep-alive");
    if (r->no_body) { r->body_done = 1; let_go(r, 1); return 0; }
    if (te && r->stream == NULL && token_in(te, "chunked")) r->chunked = 1;
    else if (cl) {
        s64 v = 0;
        for (const char *p = cl; *p; p++) { if (*p < '0' || *p > '9') return HTTP_E_PROTOCOL; v = v * 10 + (*p - '0'); if (v > (1ll << 50)) return HTTP_E_PROTOCOL; }
        r->clen = v; r->left = v;
    } else if (!r->stream) r->keep = 0;                           /* it ends with the connection */
    if (!r->clen) { r->body_done = 1; let_go(r, 1); return 0; }
    const char *ce = http_header(r, "Content-Encoding", 0);
    if (r->opts.decompress && ce) {
        int w = token_in(ce, "gzip") || token_in(ce, "x-gzip") ? ZW_GZIP : token_in(ce, "deflate") ? ZW_AUTO_DEFLATE : -1;
        if (w >= 0) { r->z = inflate_new(w, pull_body, r); if (!r->z) return HTTP_E_NOMEM; }
    }
    return 0;
}

/* resolve a Location against the current URL */
static char *resolve(const http_req *r, const char *loc)
{
    for (const char *p = loc; *p && *p != '/' && *p != '?'; p++) if (p[0] == ':' && p[1] == '/' && p[2] == '/') return dupn(loc, strlen(loc));
    char base[400];
    const http_url *u = &r->url;
    int def = (u->secure && u->port == 443) || (!u->secure && u->port == 80);
    int v6 = strchr(u->host, ':') != NULL;
    if (loc[0] == '/' && loc[1] == '/') {        /* scheme-relative */
        size_t n = strlen(u->scheme) + strlen(loc) + 2;
        char *s = tls_alloc(n);
        fmt_snprintf(s, n, "%s:%s", u->scheme, loc);
        return s;
    }
    if (def) fmt_snprintf(base, sizeof base, "%s://%s%s%s", u->scheme, v6 ? "[" : "", u->host, v6 ? "]" : "");
    else fmt_snprintf(base, sizeof base, "%s://%s%s%s:%u", u->scheme, v6 ? "[" : "", u->host, v6 ? "]" : "", u->port);
    size_t bl = strlen(base), ll = strlen(loc), pl = strlen(u->path);
    char *s = tls_alloc(bl + pl + ll + 4);
    if (!s) return NULL;
    memcpy(s, base, bl);
    if (loc[0] == '/') memcpy(s + bl, loc, ll + 1);
    else {                                        /* relative to the directory of the current path */
        size_t dl = 0;
        for (size_t i = 0; i < pl && u->path[i] != '?'; i++) if (u->path[i] == '/') dl = i + 1;
        memcpy(s + bl, u->path, dl);
        memcpy(s + bl + dl, loc, ll + 1);
    }
    return s;
}

/* HTTP/1.1: the request line and headers; whole: with the URL, as an HTTP proxy wants it. HTTP/2 takes only the fields. */
static char *make_head(http_req *r, size_t blen, int h2, int whole, size_t *len)
{
    char host[300], cred[400] = "";
    int def = (r->url.secure && r->url.port == 443) || (!r->url.secure && r->url.port == 80), v6 = strchr(r->url.host, ':') != NULL;
    size_t cap = 2048 + strlen(r->url.path) + (r->extra ? strlen(r->extra) : 0) + strlen(r->url.host), n = 0;
    char *q = tls_alloc(cap);
    if (!q) return NULL;
    if (def) fmt_snprintf(host, sizeof host, "%s%s%s", v6 ? "[" : "", r->url.host, v6 ? "]" : "");
    else fmt_snprintf(host, sizeof host, "%s%s%s:%u", v6 ? "[" : "", r->url.host, v6 ? "]" : "", r->url.port);
    if (!h2) {
        n = (size_t)fmt_snprintf(q, cap, "%s %s%s%s HTTP/1.1\r\n", r->method, whole ? "http://" : "", whole ? host : "", r->url.path);
        if (!has_header(r->extra, "Host")) n += (size_t)fmt_snprintf(q + n, cap - n, "Host: %s\r\n", host);
        if (whole && !has_header(r->extra, "Proxy-Authorization")) { proxy_header(&r->opts, cred, sizeof cred); n += (size_t)fmt_snprintf(q + n, cap - n, "%s", cred); tls_wipe(cred, sizeof cred); }
        if (r->opts.no_reuse && !has_header(r->extra, "Connection")) n += (size_t)fmt_snprintf(q + n, cap - n, "Connection: close\r\n");
    }
    if (!has_header(r->extra, "User-Agent") && r->opts.user_agent && *r->opts.user_agent)
        n += (size_t)fmt_snprintf(q + n, cap - n, "User-Agent: %.200s\r\n", r->opts.user_agent);
    if (r->opts.decompress && !has_header(r->extra, "Accept-Encoding")) n += (size_t)fmt_snprintf(q + n, cap - n, "Accept-Encoding: gzip, deflate\r\n");
    if ((blen || !strcmp(r->method, "POST") || !strcmp(r->method, "PUT")) && !has_header(r->extra, "Content-Length"))
        n += (size_t)fmt_snprintf(q + n, cap - n, "Content-Length: %llu\r\n", (unsigned long long)blen);
    if (r->extra) { size_t el = strlen(r->extra); memcpy(q + n, r->extra, el); n += el; }
    if (!h2) { memcpy(q + n, "\r\n", 2); n += 2; }
    q[n] = 0;
    *len = n;
    return q;
}
static int send_request(http_req *r, const void *body, size_t blen)
{
    hconn *c = r->conn;
    size_t n;
    char *q = make_head(r, blen, c->h2 != NULL, c->proxied, &n);
    if (!q) return HTTP_E_NOMEM;
    int e;
    if (c->h2) {
        /* the authority is the program's Host header, if it has one */
        char au[300] = "";
        for (const char *l = r->extra; l && *l; ) {
            const char *le = strstr(l, "\r\n");
            size_t k = le ? (size_t)(le - l) : strlen(l), v = 5;
            if (k > 5 && ieqn(l, "Host:", 5)) { while (v < k && l[v] == ' ') v++; if (k - v < sizeof au) { memcpy(au, l + v, k - v); au[k - v] = 0; } }
            l = le ? le + 2 : NULL;
        }
        if (!au[0]) {
            int v6 = strchr(r->url.host, ':') != NULL;
            if (r->url.port == 443) fmt_snprintf(au, sizeof au, "%s%s%s", v6 ? "[" : "", r->url.host, v6 ? "]" : "");
            else fmt_snprintf(au, sizeof au, "%s%s%s:%u", v6 ? "[" : "", r->url.host, v6 ? "]" : "", r->url.port);
        }
        e = h2_request(c->h2, r->method, r->url.scheme, au, r->url.path, q, blen > 0, &r->stream);
        if (!e && blen) e = h2_body(r->stream, body, blen, 1);
    } else {
        e = conn_write(c, q, n);
        if (!e && blen) e = conn_write(c, body, blen);
    }
    tls_wipe(q, n);
    tls_free(q);
    return e;
}

int http_execute(http_req *r, const void *body, size_t blen, const http_opts *o)
{
    static const http_opts defaults = { .max_redirects = 10 };
    r->opts = o ? *o : defaults;
    r->err = 0;
    int fresh = 0;
    for (;;) {
        let_go(r, 0);
        reset_response(r);
        r->got_any = 0;
        int e = conn_get(&r->url, &r->opts, fresh, &r->conn, &r->reused), says = e == HTTP_PROXY_SAYS;
        if (r->conn) remember(r);
        if (says) e = read_headers(r);
        else if (!e) {
            e = send_request(r, body, blen);
            int sent = e;
            if (!e || (e == HTTP_E_SEND && !r->stream)) { e = read_headers(r); if (e && sent) e = sent; }    /* (it may have answered without reading everything) */
        }
        /* a connection that had waited may have ended just now, an HTTP/2 server may be leaving: then once more on a new one. Not when an
         * answer had begun, and only for what the server cannot have done */
        if (e && !fresh && r->conn && (e == HTTP_E_AGAIN || (r->reused && !r->got_any && !r->stream && (e == HTTP_E_CLOSED || e == HTTP_E_SEND)))) { fresh = 1; continue; }
        if (e == HTTP_E_AGAIN) e = HTTP_E_CLOSED;
        if (!e && says) { r->keep = 0; r->no_body = !strcmp(r->method, "HEAD"); }
        if (!e) e = start_body(r);
        if (e) { let_go(r, 0); r->err = e; return e; }
        if (says) return 0;                       /* the proxy's own page, 407 mostly */
        fresh = 0;
        /* redirects */
        const char *loc = http_header(r, "Location", 0);
        int st = r->status;
        if (loc && (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) && r->opts.max_redirects > 0) {
            if (r->redirects >= r->opts.max_redirects) { let_go(r, 0); r->err = HTTP_E_REDIRECTS; return r->err; }
            char *next = resolve(r, loc);
            http_url nu;
            if (!next || http_parse_url(next, &nu)) { tls_free(next); return 0; }   /* a bad Location: give the 3xx to the program */
            if (r->url.secure && !nu.secure) { http_url_free(&nu); tls_free(next); return 0; }   /* no HTTPS -> HTTP downgrade (WinHTTP default) */
            if (st == 303 || ((st == 301 || st == 302) && !strcmp(r->method, "POST"))) { strcpy(r->method, "GET"); body = NULL; blen = 0; }
            u8 sink[4096];                        /* a short page with it: read it, the connection can be used again */
            for (int k = 0; !r->body_done && k < 16 && (e = raw_body(r, sink, sizeof sink)) > 0; k++) { }
            if (strcmp(nu.host, r->url.host) || nu.port != r->url.port || nu.secure != r->url.secure) drop_header(r->extra, "Authorization");      /* not for another server */
            http_url_free(&r->url);
            r->url = nu;
            tls_free(r->url_text);
            r->url_text = next;
            r->redirects++;
            continue;
        }
        return 0;
    }
}

int http_read(http_req *r, void *buf, size_t n)
{
    if (r->err) return r->err;
    if (r->d_n) {
        size_t k = n < r->d_n ? n : r->d_n;
        memcpy(buf, r->dbuf + r->d_off, k);
        r->d_off += k; r->d_n -= k;
        return (int)k;
    }
    if (n > 0x40000000) n = 0x40000000;
    int k;
    if (r->z) {
        k = inflate_read(r->z, buf, (int)n);
        if (k < 0) { r->err = HTTP_E_DECODE; return r->err; }
    } else k = raw_body(r, buf, (int)n);
    if (k < 0) r->err = k;
    return k;
}

int http_available(http_req *r)
{
    if (r->err) return r->err;
    if (!r->d_n) {
        int k = http_read(r, r->dbuf, sizeof r->dbuf);
        if (k < 0) return k;
        r->d_off = 0; r->d_n = (size_t)k;
    }
    return (int)r->d_n;
}

int http_status(const http_req *r) { return r->status; }
const char *http_reason(const http_req *r) { return r->reason ? r->reason : ""; }
const char *http_version(const http_req *r) { return r->version; }
const char *http_raw_headers(const http_req *r) { return r->raw ? r->raw : ""; }
s64 http_content_length(const http_req *r) { return r->clen; }
const char *http_url_string(const http_req *r) { return r->url_text; }
int http_redirects(const http_req *r) { return r->redirects; }
int http_cert_error(const http_req *r) { return r->cert_err; }
int http_tls_error(const http_req *r) { return r->tls_err; }
int http_is_http2(const http_req *r) { return r->h2; }
int http_reused(const http_req *r) { return r->reused; }
int http_client_cert_wanted(const http_req *r) { return r->wanted_cert; }
const tls_info *http_tls_info(const http_req *r) { return r->have_info ? &r->info : NULL; }
int http_peer_cert_der(const http_req *r, int i, const u8 **der, size_t *len)
{
    der_t d = { r->certs, r->certs ? r->certs_n : 0 }, v, whole;
    u8 tag;
    do if (!d.n || der_read(&d, &tag, &v, &whole)) return -1; while (i--);
    *der = whole.p; *len = whole.n;
    return 0;
}

void http_req_free(http_req *r)
{
    if (!r) return;
    let_go(r, 0);
    reset_response(r);
    http_url_free(&r->url);
    tls_free(r->certs);
    tls_free(r->url_text); tls_free(r->extra); tls_free(r->rbuf);
    tls_free(r);
}
