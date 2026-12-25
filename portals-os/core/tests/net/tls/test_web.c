/*
 * test_web.c - HTTP/2, connections used again, TLS sessions, proxies, revocation and client certificates of net/http, on the build machine:
 *   test_web CERTDIR HTTP_PORT HTTPS_PORT H2_PORT H2_MTLS_PORT PROXY_PORT REV_OCSP REV_CRL REV_GOOD
 * against webserver.py, h2server.js (Node's http2 = nghttp2) and proxy.py. H2_PORT 0: no Node, no HTTP/2 here (http2fuzz.c has its own server).
 */
#include "../../../net/http/http.h"
#include <stdio.h>
#include <pthread.h>
static int fails, checks;
static pthread_mutex_t pm = PTHREAD_MUTEX_INITIALIZER;
#define CHECK(c, ...) do { pthread_mutex_lock(&pm); checks++; if (!(c)) { fails++; printf("FAIL: "); } else printf("   ok "); printf(__VA_ARGS__); printf("\n"); pthread_mutex_unlock(&pm); } while (0)
static x509_store roots;
static const x509_store *get_roots(void) { return &roots; }
typedef struct { int err, status, h2, reused, resumed, cert_err; u32 crc; size_t len; char conn[16], hcrc[16], body[400], x[1200]; } res_t;
static res_t go(const char *method, const char *url, const char *headers, const void *body, size_t bn, http_opts o, const char *want)
{
    res_t v = { 0 };
    http_req *r = http_req_new(method, url);
    if (headers) http_add_headers(r, headers);
    if (!o.max_redirects) o.max_redirects = 5;
    v.err = http_execute(r, body, bn, &o);
    v.status = http_status(r); v.h2 = http_is_http2(r); v.reused = http_reused(r); v.cert_err = http_cert_error(r);
    if (http_tls_info(r)) v.resumed = http_tls_info(r)->resumed;
    const char *h;
    if ((h = http_header(r, v.h2 ? "x-session" : "X-Conn", 0))) snprintf(v.conn, sizeof v.conn, "%s", h);
    if ((h = http_header(r, "X-Body-CRC32", 0))) snprintf(v.hcrc, sizeof v.hcrc, "%s", h);
    if (want && (h = http_header(r, want, 0))) snprintf(v.x, sizeof v.x, "%s", h);
    u8 b[9000];
    for (int n; !v.err; ) {
        n = http_read(r, b, sizeof b);
        if (n < 0) v.err = n;
        if (n <= 0) break;
        if (v.len < sizeof v.body - 1) { size_t k = (size_t)n < sizeof v.body - 1 - v.len ? (size_t)n : sizeof v.body - 1 - v.len; memcpy(v.body + v.len, b, k); }
        v.crc = crc32_update(v.crc, b, (size_t)n); v.len += (size_t)n;
    }
    http_req_free(r);
    return v;
}
static int good(const res_t *r, size_t len) { char b[16]; snprintf(b, sizeof b, "%08x", r->crc); return !r->err && r->status == 200 && r->len == len && !strcmp(b, r->hcrc); }
static char base2[80];
static void *many(void *arg)
{
    size_t k = (size_t)arg;
    char u[200];
    http_opts o = { .http2 = 1 };
    for (int i = 0; i < 6; i++) {
        size_t n = 1000 + (k * 7919 + (size_t)i * 104729) % 400000;
        res_t r;
        if ((k + (size_t)i) % 3 == 0) { u8 *p = malloc(n); memset(p, (int)k, n); snprintf(u, sizeof u, "%s/post", base2); r = go("POST", u, NULL, p, n, o, NULL); free(p); }
        else { snprintf(u, sizeof u, "%s/big?n=%zu", base2, n); r = go("GET", u, NULL, NULL, 0, o, NULL); }
        if (!good(&r, n) || !r.h2) CHECK(0, "thread %zu, request %d: %s, %d, %zu of %zu", k, i, http_error_name(r.err), r.status, r.len, n);
    }
    return NULL;
}
int main(int c, char **v)
{
    if (c < 10) return 2;
    char path[400], u[400];
    static char pem[100000];
    snprintf(path, sizeof path, "%s/roots.pem", v[1]);
    FILE *f = fopen(path, "rb"); size_t pl = fread(pem, 1, sizeof pem, f); fclose(f);
    x509_store_init(&roots); x509_store_add_pem(&roots, pem, pl); http_roots = get_roots;
    http_opts o = { 0 }, h2 = { .http2 = 1 };
    res_t r, q;
#define U(...) (snprintf(u, sizeof u, __VA_ARGS__), u)
#define GET(op, ...) go("GET", U(__VA_ARGS__), NULL, NULL, 0, op, NULL)
    /* connections used again */
    r = GET(o, "http://127.0.0.1:%s/big?n=5000", v[2]); q = GET(o, "http://127.0.0.1:%s/chunked?n=3000", v[2]);
    CHECK(good(&r, 5000) && good(&q, 3000) && !r.reused && q.reused && !strcmp(r.conn, q.conn), "HTTP: the second request goes over the same connection");
    r = GET(o, "https://127.0.0.1:%s/big?n=5000", v[3]); q = GET(o, "https://127.0.0.1:%s/hello", v[3]);
    CHECK(good(&r, 5000) && good(&q, 35) && q.reused && !strcmp(r.conn, q.conn), "HTTPS: too");
    q = go("HEAD", U("https://127.0.0.1:%s/big?n=5000", v[3]), NULL, NULL, 0, o, NULL); r = GET(o, "https://127.0.0.1:%s/redirect3", v[3]);
    CHECK(!q.err && !q.len && q.reused && r.reused && r.status == 200 && !strcmp(r.conn, q.conn), "... after HEAD, and through redirects");
    r = GET(o, "http://127.0.0.1:%s/hangup", v[2]); q = GET(o, "http://127.0.0.1:%s/hello", v[2]);
    CHECK(r.reused && good(&q, 35) && !q.reused, "the server ends a connection just as a request comes: once more on a new one");
    r = GET(o, "http://127.0.0.1:%s/hangup", v[2]); q = go("POST", U("http://127.0.0.1:%s/post", v[2]), NULL, "abc", 3, o, NULL);
    CHECK(good(&q, 3), "... a POST as well");
    r = GET(o, "http://127.0.0.1:%s/close", v[2]); q = GET(o, "http://127.0.0.1:%s/hello", v[2]);
    CHECK(good(&r, 35) && good(&q, 35) && strcmp(r.conn, q.conn), "a connection the server closed is not used");
    http_opts one = { .no_reuse = 1 };
    r = GET(one, "http://127.0.0.1:%s/hello", v[2]); q = GET(one, "http://127.0.0.1:%s/headers", v[2]);
    CHECK(!r.reused && !q.reused && strstr(q.body, "Connection: close"), "no_reuse: a connection of its own");
    /* TLS sessions */
    http_pool_trim();
    r = GET(o, "https://127.0.0.1:%s/hello", v[3]);
    CHECK(good(&r, 35) && !r.reused && r.resumed, "HTTPS: a new connection resumes the TLS session");
    for (int ver = 0x0303; ver <= 0x0304; ver++) {
        http_opts t = { .tls_min = ver, .tls_max = ver };
        r = GET(t, "https://127.0.0.1:%s/hello", v[3]); http_pool_trim(); q = GET(t, "https://127.0.0.1:%s/hello", v[3]);
        CHECK(!r.resumed && q.resumed, "... TLS 1.%d", ver - 0x0301); http_pool_trim();
        q = GET(t, "https://127.0.0.1:%s/hello", v[3]); CHECK(q.resumed && good(&q, 35), "... and a third time");
    }
    r = GET(h2, "https://127.0.0.1:%s/hello", v[3]);
    CHECK(good(&r, 35) && !r.h2, "HTTP/2 offered, the server has only HTTP/1.1");
    /* proxies */
    char px[60], pboth[120];
    snprintf(px, sizeof px, "127.0.0.1:%s", v[6]); snprintf(pboth, sizeof pboth, "http=127.0.0.1:1;https=127.0.0.1:%s", v[6]);
    http_opts p = { .proxy = px, .proxy_user = "portals", .proxy_pass = "secret" }, bad = { .proxy = px }, per = { .proxy = pboth, .proxy_user = "portals", .proxy_pass = "secret" }, by = { .proxy = "127.0.0.1:1", .proxy_bypass = "x;127.*" };
    r = go("GET", U("http://portals-tls.example:%s/headers", v[2]), NULL, NULL, 0, p, NULL);
    CHECK(!r.err && r.status == 200 && strstr(r.body, "X-Via: proxy") && !strstr(r.body, "Proxy-Auth"), "HTTP through a proxy with a password");
    r = GET(p, "https://portals-tls.example:%s/big?n=100000", v[3]); CHECK(good(&r, 100000), "HTTPS through CONNECT, the certificate is the server's");
    q = GET(p, "https://portals-tls.example:%s/hello", v[3]); CHECK(good(&q, 35) && q.reused && !strcmp(q.conn, r.conn), "... the tunnel is used again");
    r = GET(bad, "http://portals-tls.example:%s/hello", v[2]); q = GET(bad, "https://portals-tls.example:%s/hello", v[3]);
    CHECK(r.status == 407 && q.status == 407 && !q.err && !strcmp(q.body, "who are you?\n"), "without the password: 407 and the proxy's page (%d %d %s)", r.status, q.status, http_error_name(q.err));
    r = GET(per, "https://portals-tls.example:%s/hello", v[3]); q = GET(per, "http://127.0.0.1:%s/hello", v[2]);
    CHECK(good(&r, 35) && q.err == HTTP_E_CONNECT, "a proxy for each scheme");
    r = GET(by, "http://127.0.0.1:%s/hello", v[2]); q = GET(by, "http://localhost:%s/hello", v[2]); CHECK(good(&r, 35) && q.err, "bypass list");
    CHECK(http_bypass("<local>", "server") && !http_bypass("<local>", "a.b") && http_bypass(".example.com", "a.example.com") && http_bypass("example.com", "a.example.com") && !http_bypass("example.com", "badexample.com") &&
          http_bypass("*.example.com;10.*", "10.1.2.3") && http_bypass("LOCALHOST", "localhost") && !http_bypass("*.x.y", "x.y"), "bypass patterns");
    http_url hu;
    char pr[100];
    unsetenv("HTTPS_PROXY"); unsetenv("NO_PROXY"); setenv("https_proxy", "http://portals:secret@proxy.example:3128/", 1); setenv("no_proxy", "localhost,.internal", 1);
    http_parse_url("https://a.example/", &hu); CHECK(http_env_proxy(&hu, pr, sizeof pr) && !strcmp(pr, "portals:secret@proxy.example:3128"), "HTTPS_PROXY from the environment"); http_url_free(&hu);
    http_parse_url("https://a.internal/", &hu); CHECK(!http_env_proxy(&hu, pr, sizeof pr), "NO_PROXY"); http_url_free(&hu);
    /* revocation */
    http_opts rv = { .check_revocation = 1 };
    r = GET(rv, "https://127.0.0.1:%s/hello", v[7]); CHECK(r.err == HTTP_E_CERT && r.cert_err == X509_E_REVOKED, "revoked, says the OCSP responder (%s)", http_error_name(r.err));
    r = GET(rv, "https://127.0.0.1:%s/hello", v[8]); CHECK(r.err == HTTP_E_CERT && r.cert_err == X509_E_REVOKED, "revoked, says the CRL");
    r = GET(rv, "https://127.0.0.1:%s/hello", v[9]); CHECK(good(&r, 35), "not revoked");
    http_pool_trim(); GET(rv, "https://127.0.0.1:%s/hello", v[9]); http_pool_trim(); GET(rv, "https://127.0.0.1:%s/hello", v[7]);
    r = GET(o, "http://127.0.0.1:%s/asked", v[2]); CHECK(!strcmp(r.body, "/ocsp/rev-ocsp\n/crl/rev-crl\n/ocsp/rev-good"), "each was asked for once: the answers are kept");
    r = GET(o, "https://127.0.0.1:%s/hello", v[7]); CHECK(good(&r, 35), "not asked: not known");
    if (strcmp(v[4], "0")) {
        snprintf(base2, sizeof base2, "https://127.0.0.1:%s", v[4]);
        r = GET(h2, "%s/big?n=3000000", base2); CHECK(good(&r, 3000000) && r.h2, "HTTP/2: 3 MB (%s)", http_error_name(r.err));
        q = GET(h2, "%s/big?n=0", base2); CHECK(good(&q, 0) && q.reused && !strcmp(q.conn, r.conn), "... an empty body, the same connection");
        static u8 post[700000];
        for (size_t i = 0; i < sizeof post; i++) post[i] = (u8)(i * 13);
        r = go("POST", U("%s/post", base2), "Content-Type: x/y", post, sizeof post, h2, NULL); CHECK(good(&r, sizeof post) && r.crc == crc32_update(0, post, sizeof post), "... POST 700000 bytes against windows of 20000");
        r = go("GET", U("%s/headers", base2), "X-Test: One Two\r\nConnection: keep-alive\r\nCookie: secret=1\r\nTE: chunked", NULL, 0, h2, NULL);
        CHECK(!r.err && strstr(r.body, ":method: GET\n:scheme: https\n") && strstr(r.body, "x-test: One Two\n") && strstr(r.body, "cookie: secret=1") && !strstr(r.body, "connection") && !strstr(r.body, "te:"), "... header fields");
        r = GET(h2, "%s/trailers", base2); CHECK(!r.err && !strcmp(r.body, "with trailers"), "... trailers");
        r = go("GET", U("%s/chars", base2), NULL, NULL, 0, h2, "x-chars");
        int ok = strlen(r.x) == 600 + 95 + 128 + 1;
        for (int i = 0; ok && i < 95; i++) ok = (u8)r.x[600 + i] == 32 + i;
        for (int i = 0; ok && i < 128; i++) ok = (u8)r.x[695 + i] == 128 + i;
        CHECK(ok, "... Huffman: every character");
        for (int i = 0; i < 3; i++) { r = go("GET", U("%s/many", base2), NULL, NULL, 0, h2, "x-h199"); CHECK(!r.err && !strncmp(r.x, "value 199 zzz", 13), "... 200 header fields (a table that overflows), after a 103 (%s)", http_error_name(r.err)); }
        r = GET(h2, "%s/reset?n=5000", base2); CHECK(r.err < 0 && r.len <= 5000, "... a stream that breaks off is an error (%s, %zu bytes)", http_error_name(r.err), r.len);
        q = GET(h2, "%s/hello-404", base2); CHECK(!q.err && q.status == 404 && q.h2, "... the others go on");
        http_req *half = http_req_new("GET", U("%s/big?n=2000000", base2));
        http_execute(half, NULL, 0, &h2); http_read(half, post, 1000); http_req_free(half);
        q = GET(h2, "%s/big?n=1500000", base2); CHECK(good(&q, 1500000) && q.reused, "... one that is given up does not hold back the next");
        r = GET(h2, "%s/goaway", base2); struct timespec z = { 0, 300000000 }; nanosleep(&z, NULL); q = GET(h2, "%s/big?n=10", base2);
        CHECK(!r.err && good(&q, 10) && strcmp(r.conn, q.conn), "... GOAWAY: a new connection (%s, session %s; %s, session %s)", http_error_name(r.err), r.conn, http_error_name(q.err), q.conn);
        pthread_t th[24];
        for (size_t i = 0; i < 24; i++) pthread_create(&th[i], NULL, many, (void *)i);
        for (int i = 0; i < 24; i++) pthread_join(th[i], NULL);
        q = GET(h2, "%s/big?n=10", base2); CHECK(good(&q, 10) && atoi(q.conn) < 27, "... 24 threads, 144 requests at the same time (%s sessions)", q.conn);
        http_opts t = p; t.http2 = 1;
        r = GET(t, "https://portals-tls.example:%s/big?n=70000", v[4]); CHECK(good(&r, 70000) && r.h2, "... through a proxy");
        /* client certificates */
        x509 *mine[2]; tls_privkey key; size_t pos = 0, dl; char label[40]; u8 *der;
        snprintf(path, sizeof path, "%s/client-ec-chain.pem", v[1]); f = fopen(path, "rb"); pl = fread(pem, 1, sizeof pem, f); fclose(f);
        for (int i = 0; i < 2; i++) { pem_next(pem, pl, &pos, label, sizeof label, &der, &dl); mine[i] = x509_new(der, dl); free(der); }
        snprintf(path, sizeof path, "%s/client-ec.key", v[1]); f = fopen(path, "rb"); pl = fread(pem, 1, sizeof pem - 1, f); pem[pl] = 0; fclose(f); privkey_parse_pem(&key, pem, pl);
        http_opts cc = { .http2 = 1, .client_certs = mine, .n_client_certs = 2, .client_key = &key };
        r = go("GET", U("https://127.0.0.1:%s/big?n=9", v[5]), NULL, NULL, 0, cc, "x-peer"); CHECK(good(&r, 9) && !strcmp(r.x, "Portals Test Client"), "client certificate: the server knows who it is (%s)", r.x);
        r = GET(h2, "https://127.0.0.1:%s/big?n=9", v[5]); CHECK(r.err < 0, "... without one it is refused (%s)", http_error_name(r.err));
        x509_delete(mine[0]); x509_delete(mine[1]); privkey_free(&key);
    }
    http_pool_trim();
    printf("== web: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
