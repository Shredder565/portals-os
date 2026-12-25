/*
 * conn.c - the connections of the HTTP client, see conn.h.
 *
 * The pool belongs to the process: a connection waits up to 60 s for another request to the same scheme, host and port with
 * the same proxy, TLS versions, ignored errors and client certificate; at most 16 wait. HTTP/2 connections stay in the pool
 * while they are in use. TLS sessions of the last 32 servers are kept to get in again without certificates (tls.h
 * tls_session); a resumed connection's certificate is checked again all the same.
 */
#include "conn.h"
#define RAW_CAP (5 + TLS_MAX_PLAIN + 2048)
#define IDLE_MS 60000
#define MAX_IDLE 16
#define MAX_SESSIONS 32

static hsync lk;                                 /* pool and sessions */
static hconn *pool;
static struct { char *key; tls_session *s; } kept[MAX_SESSIONS];
static int kept_at;

static char *dup_str(const char *s) { size_t n = strlen(s) + 1; char *d = tls_alloc(n); if (d) memcpy(d, s, n); return d; }
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* ---- TLS sessions ---- */
static void session_keep(const char *key, tls_session *s)
{
    char *k = s ? dup_str(key) : NULL;
    if (!k) { tls_session_free(s); return; }
    sync_lock(&lk);
    int at = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) if (kept[i].key && !strcmp(kept[i].key, key)) at = i;
    if (at < 0) at = kept_at++ % MAX_SESSIONS;
    char *ok = kept[at].key;
    tls_session *os = kept[at].s;
    kept[at].key = k; kept[at].s = s;
    sync_unlock(&lk);
    tls_free(ok); tls_session_free(os);
}
static tls_session *session_take(const char *key)
{
    tls_session *s = NULL;
    sync_lock(&lk);
    for (int i = 0; i < MAX_SESSIONS; i++) if (kept[i].key && !strcmp(kept[i].key, key)) { s = kept[i].s; tls_free(kept[i].key); kept[i].key = NULL; kept[i].s = NULL; }
    sync_unlock(&lk);
    if (s && !tls_session_usable(s)) { tls_session_free(s); s = NULL; }
    return s;
}
static void on_session(void *ctx, tls_session *s) { session_keep(((hconn *)ctx)->key, s); }

/* ---- moving bytes ---- */
static int send_out(hconn *c)                    /* (c->io held, or nobody else has the connection yet) */
{
    size_t n;
    const u8 *p;
    while ((p = tls_output(c->t, &n)) && n) {
        int w = netio_send(c->s, p, n > 0x100000 ? 0x100000 : (int)n);
        if (w <= 0) return HTTP_E_SEND;
        tls_output_done(c->t, (size_t)w);
    }
    return 0;
}
static int plain_send(hconn *c, const void *p, size_t n)
{
    const u8 *b = p;
    while (n) {
        int w = netio_send(c->s, b, n > 65536 ? 65536 : (int)n);
        if (w <= 0) return HTTP_E_SEND;
        b += w; n -= (size_t)w;
    }
    return 0;
}
int conn_write(hconn *c, const void *p, size_t n)
{
    if (!c->secure) return plain_send(c, p, n);
    const u8 *b = p;
    int r = 0;
    while (n && !r) {                            /* (large bodies in pieces: sealing needs memory for the whole piece) */
        size_t k = n > 65536 ? 65536 : n;
        sync_lock(&c->io);
        r = tls_seal(c->t, b, k) ? HTTP_E_SEND : send_out(c);
        sync_unlock(&c->io);
        b += k; n -= k;
    }
    return r;
}
int conn_read(hconn *c, u8 *buf, size_t n)       /* one thread at a time */
{
    if (c->p_n) {
        size_t k = n < c->p_n ? n : c->p_n;
        memcpy(buf, c->plain + c->p_off, k);
        c->p_off += k; c->p_n -= k;
        return (int)k;
    }
    if (c->eof) return 0;
    if (!c->secure) {
        int r = netio_recv(c->s, buf, (int)(n > 65536 ? 65536 : n));
        if (r == 0) c->eof = 1;
        return r;
    }
    for (;;) {
        size_t used, pl = 0;
        u8 *p;
        sync_lock(&c->io);
        int r = tls_open(c->t, c->raw, c->raw_n, &used, &p, &pl);
        if (r == TLS_DATA) { memcpy(c->plain, p, pl); c->p_off = 0; c->p_n = pl; }
        if (r == TLS_DATA || r == TLS_AGAIN) { memmove(c->raw, c->raw + used, c->raw_n - used); c->raw_n -= used; }
        if (r == TLS_AGAIN) send_out(c);         /* a KeyUpdate answer */
        sync_unlock(&c->io);
        if (r == TLS_DATA) return conn_read(c, buf, n);
        if (r == TLS_AGAIN) continue;
        if (r == TLS_CLOSED) { c->eof = 1; return 0; }
        if (r != TLS_NEED_MORE) { c->tls_err = r; return HTTP_E_TLS; }
        int got = netio_recv(c->s, c->raw + c->raw_n, (int)(RAW_CAP - c->raw_n));
        if (got == 0) { c->eof = 1; return 0; }  /* no close_notify: accept (lengths are checked above us) */
        if (got < 0) return got;
        c->raw_n += (size_t)got;
    }
}
static int io_send(void *ctx, const void *p, size_t n) { return conn_write(ctx, p, n); }
static int io_recv(void *ctx, u8 *p, size_t n) { return conn_read(ctx, p, n); }
static int io_pending(void *ctx)
{
    hconn *c = ctx;
    return c->p_n || (c->raw_n >= 5 && c->raw_n >= 5 + (size_t)(c->raw[3] << 8 | c->raw[4])) || (!c->eof && netio_pending(c->s));
}

/* ---- proxies ---- */
int http_bypass(const char *list, const char *host)
{
    for (const char *p = list; p && *p; ) {
        while (*p == ';' || *p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ';' && *e != ',' && *e != ' ') e++;
        size_t n = (size_t)(e - p);
        if (n >= 3 && !memcmp(p, "://", 3)) { p += 3; n -= 3; }
        if (n == 7 && !memcmp(p, "<local>", 7)) { if (!strchr(host, '.') && !strchr(host, ':')) return 1; }
        else if (n) {                            /* * matches anything; ".x" and "x" (NO_PROXY's way) also what ends in .x */
            size_t i = 0, j = 0, star = (size_t)-1, mark = 0, hl = strlen(host);
            while (j < hl) {
                if (i < n && p[i] == '*') { star = i++; mark = j; }
                else if (i < n && lc((u8)p[i]) == lc((u8)host[j])) i++, j++;
                else if (star != (size_t)-1) { i = star + 1; j = ++mark; }
                else break;
            }
            while (i < n && p[i] == '*') i++;
            if (j == hl && i == n) return 1;
            size_t skip = p[0] == '.' ? 1 : 0, m = n - skip;
            if (m && !memchr(p, '*', n) && hl > m && host[hl - m - 1] == '.') {
                size_t k = 0;
                while (k < m && lc((u8)p[skip + k]) == lc((u8)host[hl - m + k])) k++;
                if (k == m) return 1;
            }
        }
        p = e;
    }
    return 0;
}
int http_env_proxy(const http_url *u, char *out, size_t max)
{
    const char *no = netio_env("NO_PROXY"), *v;
    if (!no) no = netio_env("no_proxy");
    if (no && (!strcmp(no, "*") || http_bypass(no, u->host))) return 0;
    v = netio_env(u->secure ? "HTTPS_PROXY" : "http_proxy");                 /* (HTTP_PROXY in capitals can be a request's header in a CGI program: only the small one counts, as in curl) */
    if (!v && u->secure) v = netio_env("https_proxy");
    if (!v) v = netio_env("ALL_PROXY");
    if (!v) v = netio_env("all_proxy");
    if (!v || !*v) return 0;
    const char *s = strstr(v, "://");
    if (s) { if (s - v != 4 || lc((u8)v[0]) != 'h') return 0; v = s + 3; }      /* (http://; not socks, not a proxy that wants TLS itself) */
    size_t n = 0;
    while (v[n] && v[n] != '/') n++;
    if (n >= max) return 0;
    memcpy(out, v, n); out[n] = 0;
    return n > 0;
}
/* the proxy for this scheme out of o->proxy: 1 host and port, 0 none */
static int proxy_of(const http_url *u, const http_opts *o, char *host, size_t max, u16 *port)
{
    if (!o->proxy || !*o->proxy || http_bypass(o->proxy_bypass, u->host)) return 0;
    const char *best = NULL;
    size_t bn = 0;
    for (const char *p = o->proxy; *p; ) {
        while (*p == ';' || *p == ' ') p++;
        const char *e = p, *q;
        while (*e && *e != ';' && *e != ' ') e++;
        for (q = p; q < e && *q != '='; q++) { }
        if (q == e) { if (e > p && !best) { best = p; bn = (size_t)(e - p); } }
        else if ((size_t)(q - p) == strlen(u->scheme) && !memcmp(p, u->scheme, (size_t)(q - p))) { best = q + 1; bn = (size_t)(e - q - 1); }
        p = e;
    }
    if (!best) return 0;
    if (bn > 7 && !memcmp(best, "http://", 7)) { best += 7; bn -= 7; }
    if (bn && best[bn - 1] == '/') bn--;
    size_t hn = bn;
    *port = 80;
    for (size_t i = 0; i < bn; i++) if (best[i] == ':' && !memchr(best + i + 1, ':', bn - i - 1) && !memchr(best + i, ']', bn - i)) { hn = i; u32 v = 0; for (size_t k = i + 1; k < bn && best[k] >= '0' && best[k] <= '9'; k++) v = v * 10 + (u32)(best[k] - '0'); *port = (u16)v; }
    if (hn > 1 && best[0] == '[') { best++; hn -= 2; }
    if (!hn || hn >= max) return 0;
    memcpy(host, best, hn); host[hn] = 0;
    return 1;
}
int proxy_header(const http_opts *o, char *out, size_t max)
{
    char t[256];
    out[0] = 0;
    if (!o->proxy_user || !*o->proxy_user) return 0;
    int n = fmt_snprintf(t, sizeof t, "%s:%s", o->proxy_user, o->proxy_pass ? o->proxy_pass : ""), k = fmt_snprintf(out, max, "Proxy-Authorization: Basic ");
    if (n >= (int)sizeof t) { out[0] = 0; return 0; }
    int b = base64_encode((const u8 *)t, (size_t)n, out + k, max - (size_t)k - 3, 0);
    tls_wipe(t, sizeof t);
    if (b < 0) { out[0] = 0; return 0; }
    memcpy(out + k + b, "\r\n", 3);
    return k + b + 2;
}
static int proxy_connect(hconn *c, const http_url *u, const http_opts *o)       /* a tunnel. HTTP_PROXY_SAYS: no; the answer is in c->plain */
{
    char q[1200], cred[400];
    const char *a = strchr(u->host, ':') ? "[" : "", *z = *a ? "]" : "";
    proxy_header(o, cred, sizeof cred);
    int n = fmt_snprintf(q, sizeof q, "CONNECT %s%s%s:%u HTTP/1.1\r\nHost: %s%s%s:%u\r\n%s\r\n", a, u->host, z, u->port, a, u->host, z, u->port, cred);
    int r = plain_send(c, q, (size_t)n);
    tls_wipe(q, sizeof q);
    if (r) return r;
    size_t k = 0;
    while (k < sizeof c->plain - 1) {            /* byte by byte: what is behind the empty line is TLS */
        r = netio_recv(c->s, c->plain + k, 1);
        if (r <= 0) return r ? r : HTTP_E_CLOSED;
        k++;
        if (k >= 4 && !memcmp(c->plain + k - 4, "\r\n\r\n", 4)) break;
    }
    if (k < 12 || memcmp(c->plain, "HTTP/1.", 7)) return HTTP_E_PROTOCOL;
    if (c->plain[9] == '2') return 0;
    c->p_off = 0; c->p_n = k;
    return HTTP_PROXY_SAYS;
}

/* ---- opening ---- */
static int check_certificate(hconn *c, const http_url *u, const http_opts *o)     /* the chain, the name, revocation (WinHTTP's order of checks) */
{
    x509 *const *peer;
    int np = tls_peer_certs(c->t, &peer);
    x509_chain ch;
    x509_verify_chain(http_roots ? http_roots() : NULL, peer, np, NULL, tls_time(), X509_PURPOSE_SERVER, &ch);
    u32 st = ch.status;
    if (o->cert_ignore & HTTP_IGNORE_UNKNOWN_CA) st &= ~(X509_TRUST_UNTRUSTED_ROOT | X509_TRUST_PARTIAL_CHAIN);
    if (o->cert_ignore & HTTP_IGNORE_DATE_INVALID) st &= ~X509_TRUST_NOT_TIME_VALID;
    if (o->cert_ignore & HTTP_IGNORE_WRONG_USAGE) st &= ~X509_TRUST_NOT_VALID_FOR_USAGE;
    if (!np) return X509_E_PARSE;
    if (st & X509_TRUST_NOT_SIGNATURE_VALID) return X509_E_SIGNATURE;
    if (st & X509_TRUST_UNTRUSTED_ROOT) return X509_E_UNTRUSTED;
    if (st & X509_TRUST_PARTIAL_CHAIN) return X509_E_PARTIAL;
    if (st & X509_TRUST_NOT_TIME_VALID) return X509_E_EXPIRED;
    if (st & X509_TRUST_INVALID_BASIC_CONSTRAINTS) return X509_E_BASIC_CONSTRAINTS;
    if (st & X509_TRUST_INVALID_NAME_CONSTRAINTS) return X509_E_NAME_CONSTRAINTS;
    if (st & X509_TRUST_NOT_VALID_FOR_USAGE) return X509_E_USAGE;
    if (st & X509_TRUST_INVALID_EXTENSION) return X509_E_EXTENSION;
    if (!(o->cert_ignore & HTTP_IGNORE_CN_INVALID) && !x509_match_host(peer[0], u->host)) return X509_E_HOSTNAME;
    if (ch.n > 1) {
        const u8 *sp;
        size_t sn;
        rev_info i;
        int r = tls_stapled_ocsp(c->t, &sp, &sn) ? REV_BAD : ocsp_check(sp, sn, ch.certs[0], ch.certs[1], tls_time(), &i);
        if (r == REV_BAD && o->check_revocation) r = rev_lookup(ch.certs[0], ch.certs[1], o->connect_timeout && o->connect_timeout < 5000 ? o->connect_timeout : 5000, &i);
        if (r == REV_REVOKED) return X509_E_REVOKED;
    }
    return X509_OK;
}
static int start_tls(hconn *c, const http_url *u, const http_opts *o)
{
    c->secure = 1;
    memcpy(c->host, u->host, sizeof c->host);
    c->cfg.server_name = c->host;
    c->cfg.alpn = o->http2 ? "h2,http/1.1" : "http/1.1";
    c->cfg.verify = TLS_VERIFY_NONE;             /* checked below, so the ignore flags can apply */
    c->cfg.min_version = (u16)o->tls_min; c->cfg.max_version = (u16)o->tls_max;
    c->cfg.want_ocsp = 1;
    c->cfg.new_session = on_session; c->cfg.cb_ctx = c;
    if (o->client_key && o->n_client_certs) { c->cfg.certs = o->client_certs; c->cfg.ncerts = o->n_client_certs; c->cfg.key = o->client_key; }
    c->cfg.resume = c->resume = session_take(c->key);
    c->t = tls_new(&c->cfg);
    c->raw = tls_alloc(RAW_CAP);
    if (!c->t || !c->raw) return HTTP_E_NOMEM;
    tls_start(c->t);
    for (;;) {
        int r = send_out(c);
        if (r) return r;
        size_t used;
        int t = tls_feed(c->t, c->raw, c->raw_n, &used);
        memmove(c->raw, c->raw + used, c->raw_n - used);
        c->raw_n -= used;
        if (send_out(c)) return HTTP_E_SEND;
        if (t < 0) { c->tls_err = t; return HTTP_E_TLS; }
        if (t == TLS_DONE) break;
        if (o->cancel && *o->cancel) return HTTP_E_CANCELLED;
        if (c->raw_n == RAW_CAP) return HTTP_E_TLS;
        int got = netio_recv(c->s, c->raw + c->raw_n, (int)(RAW_CAP - c->raw_n));
        if (got <= 0) return got == HTTP_E_TIMEOUT ? got : HTTP_E_TLS;
        c->raw_n += (size_t)got;
    }
    tls_get_info(c->t, &c->info);
    c->have_info = 1;
    if (c->resume && c->info.resumed && c->info.version == TLS_V12) {        /* (may be used again, unless a newer one came) */
        tls_session *s = c->resume, *newer = session_take(c->key);
        c->cfg.resume = c->resume = NULL;
        session_keep(c->key, newer ? newer : s);
        if (newer) tls_session_free(s);
    }
    c->cfg.resume = NULL;
    tls_session_free(c->resume); c->resume = NULL;
    c->cfg.certs = NULL; c->cfg.ncerts = 0; c->cfg.key = NULL;               /* (they are the caller's) */
    x509 *const *peer;
    int np = tls_peer_certs(c->t, &peer);
    size_t total = 0;
    for (int i = 0; i < np; i++) total += peer[i]->len;
    if (total && (c->certs = tls_alloc(total)) != NULL) for (int i = 0; i < np; i++) { memcpy(c->certs + c->certs_n, peer[i]->der, peer[i]->len); c->certs_n += peer[i]->len; }
    c->cert_err = check_certificate(c, u, o);
    return c->cert_err ? HTTP_E_CERT : 0;
}
static void conn_free(hconn *c)
{
    if (!c) return;
    h2_free(c->h2);
    if (c->open) {
        if (c->t && tls_handshake_done(c->t)) { tls_close_notify(c->t); send_out(c); }
        netio_close(c->s);
    }
    tls_conn_free(c->t);
    tls_session_free(c->resume);
    tls_free(c->raw); tls_free(c->certs); tls_free(c->key);
    tls_wipe(c, sizeof *c);
    tls_free(c);
}
static int conn_open(hconn *c, const http_url *u, const http_opts *o)
{
    char ph[256];
    u16 pp = 0;
    int proxy = proxy_of(u, o, ph, sizeof ph, &pp);
    int r = netio_connect(proxy ? ph : u->host, proxy ? pp : u->port, o->connect_timeout ? o->connect_timeout : 60000, &c->s, c->addr, sizeof c->addr);
    if (r) return r;
    c->open = 1;
    netio_set_timeouts(c->s, o->recv_timeout ? o->recv_timeout : 30000, o->send_timeout ? o->send_timeout : 30000);
    if (!u->secure) { c->proxied = proxy; return 0; }
    if (proxy && (r = proxy_connect(c, u, o)) != 0) return r;
    if ((r = start_tls(c, u, o)) != 0) return r;
    if (o->http2 && !strcmp(c->info.alpn, "h2")) {
        h2_io io = { c, io_send, io_recv, io_pending };
        if (!(c->h2 = h2_open(&io))) return HTTP_E_NOMEM;
    }
    return 0;
}

/* ---- the pool ---- */
static char *make_key(const http_url *u, const http_opts *o)
{
    char ph[256] = "", id[41] = "";
    u16 pp = 0;
    if (!proxy_of(u, o, ph, sizeof ph, &pp)) ph[0] = 0;
    if (o->client_key && o->n_client_certs) for (int i = 0; i < 20; i++) fmt_snprintf(id + 2 * i, 3, "%02x", o->client_certs[0]->sha1[i]);
    size_t max = 900;
    char *k = tls_alloc(max);
    if (k) fmt_snprintf(k, max, "%s %s %u %s %u %s %x %x-%x %d%d %s", u->scheme, u->host, u->port, ph, pp, ph[0] && o->proxy_user ? o->proxy_user : "", o->cert_ignore, o->tls_min, o->tls_max, !!o->http2, !!o->check_revocation, id);
    return k;
}
static hconn *unlink_old(int all)                /* (locked) those that waited too long, or are too many: a list to free */
{
    hconn *out = NULL;
    int n = 0;
    u64 now = netio_ms();
    for (hconn **p = &pool; *p; ) {
        hconn *c = *p;
        if (!c->refs && (all || now - c->idle_since > IDLE_MS || ++n > MAX_IDLE)) { *p = c->next; c->next = out; out = c; } else p = &c->next;
    }
    return out;
}
static void free_list(hconn *c) { while (c) { hconn *n = c->next; conn_free(c); c = n; } }
void http_pool_trim(void) { sync_lock(&lk); hconn *l = unlink_old(1); sync_unlock(&lk); free_list(l); }

int conn_get(const http_url *u, const http_opts *o, int fresh, hconn **out, int *reused)
{
    *reused = 0;
    char *key = make_key(u, o);
    *out = NULL;
    if (!key) return HTTP_E_NOMEM;
    while (!fresh && !o->no_reuse) {
        hconn *c, **p;
        sync_lock(&lk);
        hconn *old = unlink_old(0);
        for (p = &pool; (c = *p) != NULL; p = &c->next) if (!strcmp(c->key, key) && (c->h2 || !c->refs)) break;
        if (c) { c->refs++; if (!c->h2) { *p = c->next; c->next = NULL; } }      /* HTTP/2 stays in the pool */
        sync_unlock(&lk);
        free_list(old);
        if (!c) break;
        if (c->h2 ? h2_usable(c->h2) : !c->p_n && !c->raw_n && !netio_pending(c->s)) {        /* (something to read on a waiting connection: its end) */
            netio_set_timeouts(c->s, o->recv_timeout ? o->recv_timeout : 30000, o->send_timeout ? o->send_timeout : 30000);
            tls_free(key);
            *out = c; *reused = 1;
            return 0;
        }
        conn_put(c, 0);
    }
    hconn *c = tls_alloc(sizeof *c);
    if (!c) { tls_free(key); return HTTP_E_NOMEM; }
    memset(c, 0, sizeof *c);
    c->key = key; c->refs = 1;
    int r = conn_open(c, u, o);
    *out = c;                                    /* also when it failed: http.c takes the reasons from it */
    if (!r && c->h2 && !o->no_reuse) { sync_lock(&lk); c->next = pool; pool = c; sync_unlock(&lk); }
    return r;
}
void conn_put(hconn *c, int again)
{
    if (!c) return;
    hconn *old = NULL;
    sync_lock(&lk);
    int in = 0;
    hconn **p;
    for (p = &pool; *p; p = &(*p)->next) if (*p == c) { in = 1; break; }
    c->refs--;
    c->idle_since = netio_ms();
    if (!again && in) { *p = c->next; in = 0; }  /* nobody new on it; those who are on it finish */
    if (again && !in && !c->h2 && !c->refs) { c->next = pool; pool = c; in = 1; }
    int gone = !in && !c->refs;
    old = unlink_old(0);
    sync_unlock(&lk);
    if (gone) conn_free(c);
    free_list(old);
}
