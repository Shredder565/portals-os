/*
 * tlstool.c - the Portals TLS engine (core/net/tls) on the build machine:
 *
 *   tlstool selftest CERTDIR
 *       our client against our server in memory: TLS 1.2 and 1.3, every
 *       suite, x25519/P-256/P-384 (and HelloRetryRequest), RSA, ECDSA P-256
 *       and P-384 certificates, ALPN, data both ways, key update, close.
 *   tlstool client HOST PORT ROOTS [--name N] [--v12|--v13] [--suite HEX]
 *                  [--group x25519|p256|p384] [--alpn LIST] [--expect ERR]
 *       connects (TCP), verifies the chain against ROOTS (PEM) and the name,
 *       sends "ping", expects "pong..." back (openssl s_server -rev style:
 *       any reply counts), prints "RESULT ok version suite group".
 *   tlstool server PORT CHAIN KEY [--v12|--v13] [--alpn LIST]
 *       one connection: handshake, read a line, answer "pong <line>".
 */
#include "../../../net/tls/tls.h"
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    *len = fread(b, 1, (size_t)n, f);
    b[*len] = 0;
    fclose(f);
    return b;
}

static int load_chain(const char *path, x509 **out, int max)
{
    size_t len, pos = 0, dl;
    char *pem = slurp(path, &len), label[64];
    u8 *der;
    int n = 0;
    while (pem && n < max && pem_next(pem, len, &pos, label, sizeof label, &der, &dl) == 0) {
        out[n] = x509_new(der, dl);
        if (out[n]) n++;
        free(der);
    }
    free(pem);
    return n;
}

static int load_key(const char *path, tls_privkey *k)
{
    size_t len;
    char *pem = slurp(path, &len);
    int r = pem ? privkey_parse_pem(k, pem, len) : -1;
    free(pem);
    return r;
}

/* ---- in-memory pairs --------------------------------------------------------------------- */
typedef struct { u8 *p; size_t n, cap; } pipe_t;
static void pipe_put(pipe_t *q, const u8 *d, size_t n)
{
    if (q->n + n > q->cap) { q->cap = (q->n + n) * 2 + 4096; q->p = realloc(q->p, q->cap); }
    memcpy(q->p + q->n, d, n); q->n += n;
}
static void pipe_take(pipe_t *q, size_t n) { memmove(q->p, q->p + n, q->n - n); q->n -= n; }
static void flush(tls_conn *c, pipe_t *q)
{
    size_t n;
    const u8 *p = tls_output(c, &n);
    if (n) { pipe_put(q, p, n); tls_output_done(c, n); }
}

/* drive both sides until both finished; returns 0 or the first error */
static int pump(tls_conn *cl, tls_conn *sv, pipe_t *c2s, pipe_t *s2c)
{
    int cd = 0, sd = 0;
    for (int round = 0; round < 50 && !(cd && sd); round++) {
        flush(cl, c2s);
        size_t used;
        if (!sd) {
            int r = tls_feed(sv, c2s->p, c2s->n, &used);
            pipe_take(c2s, used);
            flush(sv, s2c);
            if (r < 0) return r;
            if (r == TLS_DONE) sd = 1;
        }
        if (!cd) {
            int r = tls_feed(cl, s2c->p, s2c->n, &used);
            pipe_take(s2c, used);
            flush(cl, c2s);
            if (r < 0) return r;
            if (r == TLS_DONE) cd = 1;
        }
    }
    return cd && sd ? 0 : TLS_E_STATE;
}

/* read one application record from a pipe */
static int recv_app(tls_conn *c, pipe_t *q, u8 *out, size_t *n)
{
    for (;;) {
        size_t used, pl;
        u8 *p;
        int r = tls_open(c, q->p, q->n, &used, &p, &pl);
        if (r == TLS_DATA) { memcpy(out, p, pl); *n = pl; pipe_take(q, used); return 0; }
        if (r == TLS_AGAIN) { pipe_take(q, used); continue; }
        return r;
    }
}

static void keep_session(void *ctx, tls_session *s) { tls_session **k = ctx; tls_session_free(*k); *k = s; }
static int selftest(const char *dir)
{
    char path[512];
    x509_store roots;
    x509_store_init(&roots);
    size_t len;
    snprintf(path, sizeof path, "%s/roots.pem", dir);
    char *pem = slurp(path, &len);
    x509_store_add_pem(&roots, pem, len);
    free(pem);
    static const char *ids[] = { "leaf-rsa", "leaf-ec", "leaf-p384", "leaf-rsa4096" };
    x509 *chains[4][4];
    int nchain[4];
    tls_privkey keys[4];
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s-chain.pem", dir, ids[i]);
        nchain[i] = load_chain(path, chains[i], 4);
        snprintf(path, sizeof path, "%s/%s.key", dir, ids[i]);
        CHECK(nchain[i] > 0 && load_key(path, &keys[i]) == 0, "load %s", ids[i]);
    }
    struct { u16 ver; u32 suites_off; int cert; int cgroups_off, sgroups_off; const char *what; } cases[] = {
        { TLS_V13, ~1u, 1, 0, 0, "1.3 AES-128-GCM, EC P-256 cert, x25519" },
        { TLS_V13, ~2u, 0, 0, 0, "1.3 AES-256-GCM, RSA cert" },
        { TLS_V13, ~4u, 2, 0, 0, "1.3 ChaCha20, EC P-384 cert" },
        { TLS_V13, ~1u, 3, 0, 0, "1.3 AES-128-GCM, RSA 4096 cert (PSS-signed)" },
        { TLS_V13, 0, 1, 0, 1, "1.3, server refuses x25519 -> HelloRetryRequest to secp256r1" },
        { TLS_V13, 0, 0, 1 | 2, 0, "1.3, client offers only secp384r1" },
        { TLS_V13, 0, 1, 1, 0, "1.3, client offers only secp256r1 (share)" },
        { TLS_V12, ~8u, 1, 0, 0, "1.2 ECDHE-ECDSA-AES128-GCM" },
        { TLS_V12, ~16u, 2, 0, 0, "1.2 ECDHE-ECDSA-AES256-GCM (P-384 key)" },
        { TLS_V12, ~32u, 1, 0, 0, "1.2 ECDHE-ECDSA-CHACHA20" },
        { TLS_V12, ~64u, 0, 0, 0, "1.2 ECDHE-RSA-AES128-GCM" },
        { TLS_V12, ~128u, 0, 0, 0, "1.2 ECDHE-RSA-AES256-GCM" },
        { TLS_V12, ~256u, 3, 0, 0, "1.2 ECDHE-RSA-CHACHA20 (RSA 4096)" },
        { TLS_V12, ~64u, 0, 1, 0, "1.2 ECDHE-RSA with secp256r1" },
        { TLS_V12, ~64u, 0, 3, 0, "1.2 ECDHE-RSA with secp384r1" },
    };
    for (size_t t = 0; t < sizeof cases / sizeof cases[0]; t++) {
        tls_config cc = { 0 }, sc = { 0 };
        cc.server_name = "portals-tls.example"; cc.verify = TLS_VERIFY_CHAIN; cc.roots = &roots;
        cc.alpn = "h2,http/1.1"; cc.max_version = cases[t].ver; cc.suites_off = cases[t].suites_off;
        cc.groups_off = cases[t].cgroups_off;
        sc.server = 1; sc.certs = chains[cases[t].cert]; sc.ncerts = nchain[cases[t].cert]; sc.key = &keys[cases[t].cert];
        sc.alpn = "http/1.1"; sc.groups_off = cases[t].sgroups_off;
        tls_conn *cl = tls_new(&cc), *sv = tls_new(&sc);
        pipe_t c2s = { 0 }, s2c = { 0 };
        tls_start(cl);
        int r = pump(cl, sv, &c2s, &s2c);
        tls_info ci, si;
        tls_get_info(cl, &ci); tls_get_info(sv, &si);
        CHECK(r == 0, "%s: handshake %s", cases[t].what, tls_error_name(r));
        if (r == 0) {
            CHECK(ci.version == cases[t].ver && ci.suite == si.suite && !strcmp(ci.alpn, "http/1.1") && !strcmp(si.sni, "portals-tls.example"),
                  "%s: negotiated %x %s alpn %s sni %s", cases[t].what, ci.version, ci.suite_name, ci.alpn, si.sni);
            /* data both ways, a big one in several records */
            static u8 big[70000], got[20000];
            for (size_t i = 0; i < sizeof big; i++) big[i] = (u8)(i * 7);
            tls_seal(cl, big, sizeof big); flush(cl, &c2s);
            size_t total = 0, n;
            int ok = 1;
            while (total < sizeof big && !recv_app(sv, &c2s, got, &n)) { if (memcmp(got, big + total, n)) ok = 0; total += n; }
            CHECK(ok && total == sizeof big, "%s: client -> server %zu bytes", cases[t].what, total);
            tls_seal(sv, "pong", 4); flush(sv, &s2c);
            CHECK(!recv_app(cl, &s2c, got, &n) && n == 4 && !memcmp(got, "pong", 4), "%s: server -> client", cases[t].what);
            /* in-place sealing (the SSPI path) */
            u8 rec[64];
            size_t hs = tls_header_size(cl), tl;
            memcpy(rec + hs, "inplace", 7);
            tls_seal_parts(cl, rec, rec + hs, 7, rec + hs + 7, &tl);
            pipe_put(&c2s, rec, hs + 7 + tl);
            CHECK(!recv_app(sv, &c2s, got, &n) && n == 7 && !memcmp(got, "inplace", 7), "%s: in-place record", cases[t].what);
            if (ci.version == TLS_V13) {      /* KeyUpdate with update_requested from the server */
                tls_key_update(sv, 1); flush(sv, &s2c);
                tls_seal(sv, "after-update", 12); flush(sv, &s2c);
                CHECK(!recv_app(cl, &s2c, got, &n) && n == 12, "%s: key update (server)", cases[t].what);
                tls_seal(cl, "client-after", 12); flush(cl, &c2s);
                CHECK(!recv_app(sv, &c2s, got, &n) && n == 12, "%s: key update answered", cases[t].what);
            }
            tls_close_notify(cl); flush(cl, &c2s);
            CHECK(recv_app(sv, &c2s, got, &n) == TLS_CLOSED, "%s: close_notify", cases[t].what);
            printf("   ok %-62s %s %s%s\n", cases[t].what, ci.suite_name, ci.group_name, ci.hrr ? " (HRR)" : "");
        }
        tls_conn_free(cl); tls_conn_free(sv);
        free(c2s.p); free(s2c.p);
    }
    /* sessions: again without certificates; client certificates; a session whose ticket is not ours any more */
    x509 *cc_chain[2][2];
    tls_privkey cc_key[2];
    int ccn[2];
    static const char *cids[] = { "client-ec", "client-rsa" };
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s.pem", dir, cids[i]); ccn[i] = load_chain(path, cc_chain[i], 1);
        snprintf(path, sizeof path, "%s/int-ec.pem", dir); ccn[i] += load_chain(path, cc_chain[i] + 1, 1);
        snprintf(path, sizeof path, "%s/%s.key", dir, cids[i]);
        CHECK(ccn[i] == 2 && !load_key(path, &cc_key[i]), "load %s", cids[i]);
    }
    for (int t = 0; t < 28; t++) {
        int v12 = t & 1, what = t / 2;            /* 0-2: resume with suite class; 3 HRR; 4 other key; 5 other name; 6 damaged binder/ticket; 7-9 EC, RSA, none but wanted; 10 required and none; 11 server wants, resumption stays off; 12 ALPN changed; 13 expired */
        static const char *const names[] = { "resume", "resume, AES-256", "resume, ChaCha20", "resume after HelloRetryRequest", "the server's ticket key changed", "another name", "a damaged ticket", "client certificate EC", "client certificate RSA", "client certificate wanted, none", "client certificate required, none", "client certificate and tickets", "resume, ALPN gone", "an old session" };
        char lab[100];
        snprintf(lab, sizeof lab, "%s %s", v12 ? "1.2" : "1.3", names[what]);
        u8 key[32], key2[32];
        memset(key, 7, 32); memset(key2, 8, 32);
        tls_config cc = { 0 }, sc = { 0 };
        tls_session *kept = NULL;
        cc.server_name = "portals-tls.example"; cc.verify = TLS_VERIFY_CHAIN; cc.roots = &roots; cc.alpn = "h2,http/1.1"; cc.new_session = keep_session; cc.cb_ctx = &kept; cc.want_ocsp = 1;
        cc.min_version = cc.max_version = v12 ? TLS_V12 : TLS_V13;
        if (what == 1 || what == 2) cc.suites_off = ~(what == 1 ? 0x92u : 0x124u);
        sc.server = 1; sc.certs = chains[1]; sc.ncerts = nchain[1]; sc.key = &keys[1]; sc.alpn = "h2"; sc.ticket_key = key;
        int cert = what == 7 || what == 11 ? 0 : what == 8 ? 1 : -1;
        if (what >= 7 && what <= 11) { sc.client_cert = what == 10 ? 2 : 1; sc.verify = TLS_VERIFY_CHAIN; sc.roots = &roots; }
        if (cert >= 0) { cc.certs = cc_chain[cert]; cc.ncerts = 2; cc.key = &cc_key[cert]; }
        if (what == 3) sc.groups_off = 1;
        for (int turn = 0; turn < 3; turn++) {
            tls_session *use = kept;
            kept = NULL;
            cc.resume = use;
            if (turn == 1 && what == 4) sc.ticket_key = key2;
            if (turn == 1 && what == 5) cc.server_name = "127.0.0.1";
            if (turn == 1 && what == 6 && use) use->ticket[use->tlen / 2] ^= 1;
            if (turn == 1 && what == 12) sc.alpn = NULL;
            if (turn == 1 && what == 13 && use) use->born -= 100000;
            tls_conn *cl = tls_new(&cc), *sv = tls_new(&sc);
            pipe_t a = { 0 }, b = { 0 };
            u8 got[100];
            size_t n;
            tls_start(cl);
            int r = pump(cl, sv, &a, &b);
            tls_info ci, si;
            if (what == 10) {
                if (!r) { tls_seal(cl, "x", 1); flush(cl, &a); r = recv_app(cl, &b, got, &n); }      /* 1.3: the client learns it with the first data */
                CHECK(r < 0, "%s: refused (%s)", lab, tls_error_name(r));
            } else {
                tls_get_info(cl, &ci); tls_get_info(sv, &si);
                int want = turn && (what < 4 || what == 12 || (what == 13 && turn == 2) || ((what == 4 || what == 5 || what == 6) && turn == 2));
                if (what == 12 && turn == 1) want = 0;
                CHECK(r == 0 && ci.resumed == want && si.resumed == want, "%s, %d: %s, resumed %d/%d, expected %d", lab, turn, tls_error_name(r), ci.resumed, si.resumed, want);
                x509 *const *pc;
                CHECK(tls_peer_certs(cl, &pc) > 0 && x509_match_host(pc[0], cc.server_name), "%s: the server's certificate is known", lab);
                CHECK(tls_peer_certs(sv, &pc) == (cert >= 0 ? 2 : 0) && ci.cert_requested == (sc.client_cert ? cert >= 0 ? 2 : 1 : 0), "%s: client certificate", lab);
                for (int k = 0; k < 2 && !r; k++) {
                    tls_seal(cl, "ping", 4); flush(cl, &a); tls_seal(sv, "pong", 4); flush(sv, &b);
                    CHECK(!recv_app(sv, &a, got, &n) && n == 4 && !memcmp(got, "ping", 4) && !recv_app(cl, &b, got, &n) && n == 4 && !memcmp(got, "pong", 4), "%s: data", lab);
                }
                u8 e1[32], e2[32];
                CHECK(!tls_export_keying(cl, "EXPORTER-test", NULL, 0, e1, 32) && !tls_export_keying(sv, "EXPORTER-test", NULL, 0, e2, 32) && !memcmp(e1, e2, 32), "%s: exporter", lab);
            }
            tls_session_free(use);
            tls_conn_free(cl); tls_conn_free(sv); free(a.p); free(b.p);
        }
        tls_session_free(kept);
        printf("   ok %s\n", lab);
    }
    for (int i = 0; i < 2; i++) { x509_delete(cc_chain[i][0]); x509_delete(cc_chain[i][1]); privkey_free(&cc_key[i]); }
    /* failures: wrong name, untrusted root, tampered record */
    {
        tls_config cc = { 0 }, sc = { 0 };
        cc.server_name = "wrong.example"; cc.verify = TLS_VERIFY_CHAIN; cc.roots = &roots;
        sc.server = 1; sc.certs = chains[1]; sc.ncerts = nchain[1]; sc.key = &keys[1];
        tls_conn *cl = tls_new(&cc), *sv = tls_new(&sc);
        pipe_t a = { 0 }, b = { 0 };
        tls_start(cl);
        int r = pump(cl, sv, &a, &b);
        CHECK(r == TLS_E_CERT && tls_verify_result(cl) && tls_verify_result(cl)->error == X509_E_HOSTNAME, "wrong host name refused (%s)", tls_error_name(r));
        int sent;
        CHECK(tls_last_alert(cl, &sent) == 46 && sent, "certificate_unknown alert sent");
        tls_conn_free(cl); tls_conn_free(sv); free(a.p); free(b.p);
        x509_store empty;
        x509_store_init(&empty);
        cc.server_name = "portals-tls.example"; cc.roots = &empty;
        cl = tls_new(&cc); sv = tls_new(&sc);
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        tls_start(cl);
        r = pump(cl, sv, &a, &b);
        CHECK(r == TLS_E_CERT && (tls_verify_result(cl)->error == X509_E_PARTIAL || tls_verify_result(cl)->error == X509_E_UNTRUSTED), "unknown root refused");
        tls_conn_free(cl); tls_conn_free(sv); free(a.p); free(b.p);
        cc.roots = &roots;
        cl = tls_new(&cc); sv = tls_new(&sc);
        memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
        tls_start(cl);
        r = pump(cl, sv, &a, &b);
        tls_seal(cl, "hello", 5); flush(cl, &a);
        a.p[a.n - 3] ^= 0x40;
        u8 got[100];
        size_t n;
        CHECK(r == 0 && recv_app(sv, &a, got, &n) == TLS_E_BAD_MAC, "tampered record refused");
        tls_conn_free(cl); tls_conn_free(sv); free(a.p); free(b.p);
    }
    for (int i = 0; i < 4; i++) { for (int k = 0; k < nchain[i]; k++) x509_delete(chains[i][k]); privkey_free(&keys[i]); }
    x509_store_free(&roots);
    printf("== tls selftest: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}

/* ---- sockets ------------------------------------------------------------------------------------ */
static int send_all(int fd, tls_conn *c)
{
    size_t n;
    const u8 *p;
    while ((p = tls_output(c, &n)) && n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return -1;
        tls_output_done(c, (size_t)w);
    }
    return 0;
}

typedef struct { u8 buf[40000]; size_t n; } rxbuf;
static int handshake(int fd, tls_conn *c, rxbuf *rx)
{
    for (;;) {
        if (send_all(fd, c)) return TLS_E_INTERNAL;
        size_t used;
        int r = tls_feed(c, rx->buf, rx->n, &used);
        memmove(rx->buf, rx->buf + used, rx->n - used); rx->n -= used;
        if (send_all(fd, c)) return TLS_E_INTERNAL;
        if (r < 0 || r == TLS_DONE) return r;
        ssize_t got = recv(fd, rx->buf + rx->n, sizeof rx->buf - rx->n, 0);
        if (got <= 0) return TLS_E_STATE;
        rx->n += (size_t)got;
    }
}
static int read_app(int fd, tls_conn *c, rxbuf *rx, u8 *out, size_t max)
{
    for (;;) {
        size_t used, pl;
        u8 *p;
        int r = tls_open(c, rx->buf, rx->n, &used, &p, &pl);
        if (r == TLS_DATA) { size_t k = pl < max ? pl : max; memcpy(out, p, k); memmove(rx->buf, rx->buf + used, rx->n - used); rx->n -= used; return (int)k; }
        if (r == TLS_AGAIN) { memmove(rx->buf, rx->buf + used, rx->n - used); rx->n -= used; send_all(fd, c); continue; }
        if (r != TLS_NEED_MORE) return r == TLS_CLOSED ? 0 : r;
        ssize_t got = recv(fd, rx->buf + rx->n, sizeof rx->buf - rx->n, 0);
        if (got <= 0) return 0;
        rx->n += (size_t)got;
    }
}

static u32 suite_bit(int hex)
{
    static const u16 ids[] = { 0x1301, 0x1302, 0x1303, 0xC02B, 0xC02C, 0xCCA9, 0xC02F, 0xC030, 0xCCA8 };
    for (int i = 0; i < 9; i++) if (ids[i] == hex) return 1u << i;
    return 0;
}

static int client(int argc, char **argv)
{
    const char *host = argv[2], *port = argv[3], *rootsf = argv[4], *name = host, *expect = NULL, *alpn = NULL;
    int twice = 0;
    static x509 *mine[4];
    static tls_privkey mykey;
    tls_config cc = { 0 };
    for (int i = 5; i < argc; i++) {
        if (!strcmp(argv[i], "--name")) name = argv[++i];
        else if (!strcmp(argv[i], "--v12")) cc.max_version = TLS_V12;
        else if (!strcmp(argv[i], "--v13")) cc.min_version = TLS_V13;
        else if (!strcmp(argv[i], "--suite")) cc.suites_off = ~suite_bit((int)strtol(argv[++i], NULL, 16));
        else if (!strcmp(argv[i], "--group")) { const char *g = argv[++i]; cc.groups_off = !strcmp(g, "x25519") ? 6 : !strcmp(g, "p256") ? 5 : 3; }
        else if (!strcmp(argv[i], "--alpn")) alpn = argv[++i];
        else if (!strcmp(argv[i], "--expect")) expect = argv[++i];
        else if (!strcmp(argv[i], "--twice")) twice = 1;                                   /* the second connection must resume the first's session */
        else if (!strcmp(argv[i], "--cert")) { cc.ncerts = load_chain(argv[++i], mine, 4); cc.certs = mine; if (load_key(argv[++i], &mykey)) return 1; cc.key = &mykey; }
        else if (!strcmp(argv[i], "--staple")) cc.want_ocsp = 1;
    }
    tls_session *kept = NULL;
    if (twice) { cc.new_session = keep_session; cc.cb_ctx = &kept; }
    x509_store roots;
    x509_store_init(&roots);
    size_t len;
    char *pem = slurp(rootsf, &len);
    x509_store_add_pem(&roots, pem, len);
    free(pem);
    cc.server_name = name; cc.verify = TLS_VERIFY_CHAIN; cc.roots = &roots; cc.alpn = alpn;
again:;
    struct addrinfo hints = { 0 }, *ai;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &ai)) { printf("RESULT fail resolve\n"); return 1; }
    int fd = -1;
    for (int tries = 0; tries < 50; tries++) {     /* the server may still be starting */
        fd = socket(ai->ai_family, SOCK_STREAM, 0);
        if (!connect(fd, ai->ai_addr, ai->ai_addrlen)) break;
        close(fd); fd = -1;
        usleep(100000);
    }
    freeaddrinfo(ai);
    if (fd < 0) { printf("RESULT fail connect\n"); return 1; }
    tls_conn *c = tls_new(&cc);
    static rxbuf rx;
    rx.n = 0;
    tls_start(c);
    int r = handshake(fd, c, &rx);
    if (r != TLS_DONE) {
        const x509_chain *ch = tls_verify_result(c);
        const char *why = ch && ch->error ? x509_error_names[ch->error] : tls_error_name(r);
        printf("RESULT fail %s (%s)\n", tls_error_name(r), why);
        close(fd);
        if (expect && ch && !strcmp(expect, x509_error_names[ch->error])) return 0;
        if (expect && !strcmp(expect, "handshake")) return 0;
        return 1;
    }
    tls_info inf;
    tls_get_info(c, &inf);
    tls_seal(c, "ping\n", 5);
    send_all(fd, c);
    u8 buf[1000];
    int n = read_app(fd, c, &rx, buf, sizeof buf - 1);
    tls_close_notify(c);
    send_all(fd, c);
    close(fd);
    if (n <= 0) { printf("RESULT fail no reply (%d)\n", n); return 1; }
    buf[n] = 0;
    const u8 *st;
    size_t stn;
    if (cc.want_ocsp) {
        x509 *const *pc;
        rev_info ri;
        int np = tls_peer_certs(c, &pc), have = !tls_stapled_ocsp(c, &st, &stn), good = have && np > 1 ? ocsp_check(st, stn, pc[0], pc[1], tls_time(), &ri) : -9;
        if (good) { printf("RESULT fail staple %d %d\n", have, good); return 1; }
    }
    if (twice == 1) {
        tls_conn_free(c);
        if (inf.resumed || !kept) { printf("RESULT fail no session to keep\n"); return 1; }
        cc.resume = kept; twice = 2; kept = NULL;
        goto again;
    }
    if (twice && !inf.resumed) { printf("RESULT fail not resumed\n"); return 1; }
    printf("RESULT ok %s%s %s %s sig %04x alpn %s reply %.20s\n", twice ? "resumed " : cc.ncerts && inf.cert_requested == 2 ? "with our certificate " : cc.want_ocsp ? "stapled " : "",inf.version == TLS_V13 ? "TLSv1.3" : "TLSv1.2", inf.suite_name,
           inf.group_name, inf.sigscheme, inf.alpn[0] ? inf.alpn : "-", (char *)buf);
    tls_conn_free(c);
    x509_store_free(&roots);
    return expect ? 1 : 0;
}

static int server(int argc, char **argv)
{
    int port = atoi(argv[2]);
    x509 *chain[4];
    tls_privkey key;
    int n = load_chain(argv[3], chain, 4);
    if (!n || load_key(argv[4], &key)) { printf("server: bad certificate or key\n"); return 1; }
    tls_config sc = { 0 };
    int times = 1;
    x509_store croots;
    x509_store_init(&croots);
    sc.server = 1; sc.certs = chain; sc.ncerts = n; sc.key = &key;
    for (int i = 5; i < argc; i++) {
        if (!strcmp(argv[i], "--v12")) sc.max_version = TLS_V12;
        else if (!strcmp(argv[i], "--v13")) sc.min_version = TLS_V13;
        else if (!strcmp(argv[i], "--alpn")) sc.alpn = argv[++i];
        else if (!strcmp(argv[i], "--groups-off")) sc.groups_off = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--tickets")) { sc.ticket_key = (const u8 *)"0123456789abcdef0123456789abcdef"; times = 2; }
        else if (!strcmp(argv[i], "--ask")) { size_t l; char *pem = slurp(argv[++i], &l); x509_store_add_pem(&croots, pem, l); free(pem); sc.client_cert = 2; sc.verify = TLS_VERIFY_CHAIN; sc.roots = &croots; }
    }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET; a.sin_port = htons((u16)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (void *)&a, sizeof a) || listen(ls, 1)) { perror("bind"); return 1; }
    printf("server: listening on %d\n", port);
    fflush(stdout);
next:;
    int fd = accept(ls, NULL, NULL);
    tls_conn *c = tls_new(&sc);
    static rxbuf rx;
    rx.n = 0;
    int r = handshake(fd, c, &rx);
    if (r != TLS_DONE) { printf("server: handshake %s\n", tls_error_name(r)); close(fd); return 1; }
    tls_info inf;
    tls_get_info(c, &inf);
    u8 buf[1000];
    int got = read_app(fd, c, &rx, buf, sizeof buf - 1);
    if (got < 0) got = 0;
    buf[got] = 0;
    char reply[1100];
    int rl = snprintf(reply, sizeof reply, "pong %s", (char *)buf);
    tls_seal(c, reply, (size_t)rl);
    tls_close_notify(c);
    send_all(fd, c);
    printf("RESULT server ok %s %s %s sni %s alpn %s got %s%s\n", inf.version == TLS_V13 ? "TLSv1.3" : "TLSv1.2", inf.suite_name,
           inf.group_name, inf.sni[0] ? inf.sni : "-", inf.alpn[0] ? inf.alpn : "-", (char *)buf, inf.hrr ? " (HRR)" : "");
    if (inf.resumed) printf("RESULT server resumed\n");
    x509 *const *pc;
    if (sc.client_cert && tls_peer_certs(c, &pc)) printf("RESULT server client-certificate\n");
    shutdown(fd, SHUT_WR);
    usleep(200000);
    close(fd);
    tls_conn_free(c);
    if (--times) goto next;
    close(ls);
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "selftest")) return selftest(argv[2]);
    if (argc >= 5 && !strcmp(argv[1], "client")) return client(argc, argv);
    if (argc >= 5 && !strcmp(argv[1], "server")) return server(argc, argv);
    fprintf(stderr, "usage: tlstool selftest DIR | client HOST PORT ROOTS [...] | server PORT CHAIN KEY [...]\n");
    return 2;
}
