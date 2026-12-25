/*
 * revfetch.c - asks whether a certificate is revoked: its OCSP responder first, then its CRL, over plain HTTP (the answers are
 * signed: ../tls/revoke.c). Like browsers it fails softly: no answer, or one that is no good, is "not known" (REV_BAD), and
 * conn.c then lets the certificate pass - someone who can keep answers away could also keep the program from connecting, and
 * a responder that is down must not take the web with it. A clear "revoked" is final.
 *
 * What was learnt is kept in memory: a good answer until the issuer's next one is due (at most 12 hours), "no answer" for 5
 * minutes so that a dead responder costs its timeout once.
 */
#include "conn.h"
#define MAX_KEPT 128
static hsync lk;
static struct { u8 id[32]; int status; s64 until; rev_info i; } kept[MAX_KEPT];
static int at;

static u8 *fetch(const char *url, const u8 *body, size_t bn, size_t max, int timeout, size_t *n)
{
    http_req *r = http_req_new(body ? "POST" : "GET", url);
    http_opts o;
    memset(&o, 0, sizeof o);
    o.max_redirects = 3; o.connect_timeout = o.recv_timeout = o.send_timeout = timeout; o.no_reuse = 1;
    if (!r) return NULL;
    if (body) http_add_headers(r, "Content-Type: application/ocsp-request");
    u8 *b = NULL;
    u64 end = netio_ms() + 2 * (u64)timeout;                         /* (also against one that sends a byte a second) */
    *n = 0;
    if (!http_execute(r, body, bn, &o) && http_status(r) == 200) {
        size_t cap = 0;
        for (;;) {
            if (*n == cap) {
                if (cap == max) break;
                size_t c = cap ? cap * 4 : 16384;
                if (c > max) c = max;
                u8 *nb = tls_realloc(b, c);
                if (!nb) break;
                b = nb; cap = c;
            }
            int k = http_read(r, b + *n, cap - *n);
            if (k == 0) { http_req_free(r); return b; }
            if (k < 0 || netio_ms() > end) break;
            *n += (size_t)k;
        }
    }
    tls_free(b);
    http_req_free(r);
    return NULL;
}
int rev_lookup(const x509 *c, const x509 *issuer, int timeout_ms, rev_info *i)
{
    char url[512];
    u8 q[160];
    s64 now = tls_time();
    int st = REV_BAD;
    memset(i, 0, sizeof *i);
    sync_lock(&lk);
    for (int k = 0; k < MAX_KEPT; k++) if (kept[k].until > now && !memcmp(kept[k].id, c->sha256, 32)) { st = kept[k].status; *i = kept[k].i; sync_unlock(&lk); return st; }
    sync_unlock(&lk);
    if (timeout_ms < 0) return REV_BAD;                                        /* only what is known already */
    size_t n;
    int ql;
    if (!x509_ocsp_url(c, url, sizeof url) && (ql = ocsp_request(c, issuer, q, sizeof q)) > 0) {
        u8 *b = fetch(url, q, (size_t)ql, 65536, timeout_ms, &n);
        if (b) st = ocsp_check(b, n, c, issuer, now, i);
        tls_free(b);
    }
    if ((st == REV_BAD || st == REV_UNKNOWN) && !x509_crl_url(c, url, sizeof url)) {
        u8 *b = fetch(url, NULL, 0, 20 << 20, timeout_ms, &n);
        if (b) { rev_info j; int r = crl_check(b, n, c, issuer, now, &j); if (r != REV_BAD) { st = r; *i = j; } }
        tls_free(b);
    }
    s64 until = st == REV_BAD ? now + 300 : i->next_update && i->next_update < now + 43200 ? i->next_update : now + 43200;
    sync_lock(&lk);
    int k = at++ % MAX_KEPT;
    memcpy(kept[k].id, c->sha256, 32); kept[k].status = st; kept[k].until = until; kept[k].i = *i;
    sync_unlock(&lk);
    return st;
}
