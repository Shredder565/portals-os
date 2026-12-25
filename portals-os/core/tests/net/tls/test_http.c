/*
 * test_http.c - net/http (the client under WinHTTP/WinINet/urlmon) and
 * net/http/inflate.c on the build machine, against webserver.py:
 *   test_http CERTDIR HTTPS_PORT HTTP_PORT EXPIRED_PORT WILDCARD_PORT
 * Checks TLS + chain + name, plain HTTP, Content-Length, chunked, gzip,
 * gzip + chunked, deflate (zlib and raw), redirects (absolute, relative,
 * 301/307 chain), POST, HEAD, 404, certificate refusals and ignore flags.
 */
#include "../../../net/http/http.h"
#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } else { printf("   ok "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static x509_store roots;
static const x509_store *get_roots(void) { return &roots; }

typedef struct { int err, status, redirects; u32 crc; size_t len; char hdrcrc[16]; char ce[32]; } result;

static result fetch(const char *method, const char *url, const void *body, size_t blen, int decompress, u32 ignore)
{
    result res = { 0 };
    http_req *r = http_req_new(method, url);
    if (!r) { res.err = HTTP_E_URL; return res; }
    http_opts o = { .max_redirects = 10, .decompress = decompress, .cert_ignore = ignore, .user_agent = "Portals-Test/1.0" };
    res.err = http_execute(r, body, blen, &o);
    if (!res.err) {
        res.status = http_status(r);
        res.redirects = http_redirects(r);
        const char *h = http_header(r, "X-Body-CRC32", 0);
        if (h) snprintf(res.hdrcrc, sizeof res.hdrcrc, "%s", h);
        h = http_header(r, "Content-Encoding", 0);
        if (h) snprintf(res.ce, sizeof res.ce, "%s", h);
        u8 buf[7777];
        int n;
        while ((n = http_read(r, buf, sizeof buf)) > 0) { res.crc = crc32_update(res.crc, buf, (size_t)n); res.len += (size_t)n; }
        if (n < 0) res.err = n;
    } else res.status = http_cert_error(r);
    http_req_free(r);
    return res;
}

static int crc_ok(const result *r) { char b[16]; snprintf(b, sizeof b, "%08x", r->crc); return !strcmp(b, r->hdrcrc); }

int main(int argc, char **argv)
{
    if (argc < 6) { fprintf(stderr, "usage: test_http CERTDIR HTTPS_PORT HTTP_PORT EXPIRED_PORT WILDCARD_PORT\n"); return 2; }
    char path[512], url[512];
    snprintf(path, sizeof path, "%s/roots.pem", argv[1]);
    FILE *f = fopen(path, "rb");
    static char pem[100000];
    size_t pl = fread(pem, 1, sizeof pem, f);
    fclose(f);
    x509_store_init(&roots);
    x509_store_add_pem(&roots, pem, pl);
    http_roots = get_roots;
    const char *hs = argv[2], *hp = argv[3], *ex = argv[4], *wi = argv[5];
    result r;
#define U(fmt, ...) (snprintf(url, sizeof url, fmt, __VA_ARGS__), url)
    r = fetch("GET", U("https://localhost:%s/hello", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 200 && r.len == 35 && crc_ok(&r), "HTTPS GET /hello (TLS, chain, name localhost): %s %d %zu", http_error_name(r.err), r.status, r.len);
    r = fetch("GET", U("https://127.0.0.1:%s/big?n=1000000", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.len == 1000000 && crc_ok(&r), "HTTPS 1 MB by IP address (SAN iPAddress): %zu bytes crc %08x", r.len, r.crc);
    r = fetch("GET", U("http://127.0.0.1:%s/chunked?n=300000", hp), NULL, 0, 0, 0);
    CHECK(!r.err && r.len == 300000 && crc_ok(&r), "HTTP chunked 300000 bytes");
    r = fetch("GET", U("https://localhost:%s/chunked?n=123457", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.len == 123457 && crc_ok(&r), "HTTPS chunked 123457 bytes");
    r = fetch("GET", U("https://localhost:%s/gzip?n=500000", hs), NULL, 0, 1, 0);
    CHECK(!r.err && r.len == 500000 && crc_ok(&r) && !strcmp(r.ce, "gzip"), "gzip decoded: %zu bytes crc %08x (%s)", r.len, r.crc, r.ce);
    r = fetch("GET", U("https://localhost:%s/gzip-chunked?n=250001", hs), NULL, 0, 1, 0);
    CHECK(!r.err && r.len == 250001 && crc_ok(&r), "gzip + chunked decoded: %zu bytes", r.len);
    r = fetch("GET", U("http://127.0.0.1:%s/deflate?n=77777", hp), NULL, 0, 1, 0);
    CHECK(!r.err && r.len == 77777 && crc_ok(&r), "deflate (zlib) decoded: %zu bytes", r.len);
    r = fetch("GET", U("http://127.0.0.1:%s/rawdeflate?n=65536", hp), NULL, 0, 1, 0);
    CHECK(!r.err && r.len == 65536 && crc_ok(&r), "deflate (raw) decoded: %zu bytes", r.len);
    r = fetch("GET", U("http://127.0.0.1:%s/gzip?n=1000", hp), NULL, 0, 0, 0);
    CHECK(!r.err && r.len == 1000 && !r.ce[0], "no Accept-Encoding: identity body");
    r = fetch("GET", U("https://localhost:%s/redirect?to=/big%%3Fn=5000", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 200 && r.redirects == 1 && r.len == 5000, "302 redirect followed (%d)", r.redirects);
    r = fetch("GET", U("https://localhost:%s/redirect3", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 200 && r.redirects == 3 && r.len == 35, "redirect chain 301/307/301 with relative Locations (%d)", r.redirects);
    r = fetch("GET", U("http://127.0.0.1:%s/redirect?to=https://localhost:%s/hello", hp, hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 200 && r.len == 35, "redirect from HTTP to HTTPS");
    static u8 post[200000];
    for (size_t i = 0; i < sizeof post; i++) post[i] = (u8)(i * 13);
    r = fetch("POST", U("https://localhost:%s/post", hs), post, sizeof post, 0, 0);
    CHECK(!r.err && r.len == sizeof post && r.crc == crc32_update(0, post, sizeof post), "POST 200000 bytes echoed");
    r = fetch("HEAD", U("https://localhost:%s/big?n=999", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 200 && r.len == 0, "HEAD: no body");
    r = fetch("GET", U("https://localhost:%s/nothing", hs), NULL, 0, 0, 0);
    CHECK(!r.err && r.status == 404, "404 status");
    r = fetch("GET", U("https://localhost:%s/hello", wi), NULL, 0, 0, 0);
    CHECK(r.err == HTTP_E_CERT && r.status == X509_E_HOSTNAME, "wrong name refused (%s)", http_error_name(r.err));
    r = fetch("GET", U("https://localhost:%s/hello", wi), NULL, 0, 0, HTTP_IGNORE_CN_INVALID);
    CHECK(!r.err && r.status == 200, "wrong name accepted with SECURITY_FLAG_IGNORE_CERT_CN_INVALID");
    r = fetch("GET", U("https://localhost:%s/hello", ex), NULL, 0, 0, 0);
    CHECK(r.err == HTTP_E_CERT && r.status == X509_E_EXPIRED, "expired certificate refused");
    r = fetch("GET", U("https://localhost:%s/hello", ex), NULL, 0, 0, HTTP_IGNORE_DATE_INVALID);
    CHECK(!r.err && r.status == 200, "expired accepted with SECURITY_FLAG_IGNORE_CERT_DATE_INVALID");
    r = fetch("GET", U("https://localhost:%s/hello", "1"), NULL, 0, 0, 0);
    CHECK(r.err == HTTP_E_CONNECT, "closed port: %s", http_error_name(r.err));
    r = fetch("GET", "https://no-such-host.invalid/", NULL, 0, 0, 0);
    CHECK(r.err == HTTP_E_RESOLVE, "unknown host: %s", http_error_name(r.err));
    http_url u;
    CHECK(!http_parse_url("https://[::1]:8443/a/b?c=d#frag", &u) && !strcmp(u.host, "::1") && u.port == 8443 && !strcmp(u.path, "/a/b?c=d") && u.secure,
          "URL with IPv6 literal, port, query, fragment");
    http_url_free(&u);
    CHECK(http_parse_url("ftp://x/", &u) != 0, "ftp:// refused");
    printf("== http: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
