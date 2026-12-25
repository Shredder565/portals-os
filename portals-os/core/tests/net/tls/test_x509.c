/*
 * test_x509.c - X.509 parsing and path validation (core/net/tls/x509.c)
 * against the PKI that mkcerts.py made, plus the Mozilla root bundle.
 *   test_x509 CERTDIR [ca-bundle.pem]
 * Each line of CERTDIR/cases.txt: name host expected leaf [chain...].
 */
#include "../../../net/tls/x509.h"
#include <stdio.h>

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

static x509 *load_cert(const char *dir, const char *file)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    size_t len, pos = 0, dl;
    char *pem = slurp(path, &len), label[64];
    u8 *der;
    x509 *c = NULL;
    if (pem && pem_next(pem, len, &pos, label, sizeof label, &der, &dl) == 0) { c = x509_new(der, dl); free(der); }
    free(pem);
    return c;
}

static const char *short_names[] = { "ok", "parse", "untrusted", "partial", "expired", "signature", "basic-constraints",
                                     "usage", "name-constraints", "hostname", "extension", "revoked" };

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    char path[512];
    size_t len;
    x509_store roots;
    x509_store_init(&roots);
    snprintf(path, sizeof path, "%s/roots.pem", dir);
    char *pem = slurp(path, &len);
    CHECK(pem && x509_store_add_pem(&roots, pem, len) == 3, "3 test roots loaded");
    free(pem);
    s64 now = (s64)time(NULL);

    snprintf(path, sizeof path, "%s/cases.txt", dir);
    FILE *f = fopen(path, "r");
    char line[1024];
    int ncases = 0;
    while (f && fgets(line, sizeof line, f)) {
        char *tok[12];
        int nt = 0;
        for (char *p = strtok(line, " \n"); p && nt < 12; p = strtok(NULL, " \n")) tok[nt++] = p;
        if (nt < 4) continue;
        x509 *peer[10];
        int np = 0, ok = 1;
        for (int i = 3; i < nt; i++) { peer[np] = load_cert(dir, tok[i]); if (!peer[np]) ok = 0; np++; }
        CHECK(ok, "%s: certificates parse", tok[0]);
        if (!ok) continue;
        x509_chain ch;
        int e = x509_verify_chain(&roots, peer, np, tok[1], now, X509_PURPOSE_SERVER, &ch);
        CHECK(!strcmp(short_names[e], tok[2]), "%-24s host %-22s expected %-17s got %s (status 0x%x, chain %d%s)",
              tok[0], tok[1], tok[2], short_names[e], ch.status, ch.n, ch.trusted ? ", trusted" : "");
        if (!strcmp(short_names[e], tok[2])) printf("   ok %-24s %-22s -> %s (chain of %d)\n", tok[0], tok[1], short_names[e], ch.n);
        for (int i = 0; i < np; i++) x509_delete(peer[i]);
        ncases++;
    }
    if (f) fclose(f);
    CHECK(ncases >= 20, "cases run: %d", ncases);

    /* revocation: OCSP responses and CRLs (revoke.txt), then each of them damaged: no answer may be made up, nothing may be read outside */
    snprintf(path, sizeof path, "%s/revoke.txt", dir);
    f = fopen(path, "r");
    int nrev = 0, wrong = 0;
    long tried = 0;
    while (f && fgets(line, sizeof line, f)) {
        char kind[8], file[80], cn[80], in[80], want[16];
        if (sscanf(line, "%7s %79s %79s %79s %15s", kind, file, cn, in, want) != 5) continue;
        x509 *c = load_cert(dir, cn), *is = load_cert(dir, in);
        snprintf(path, sizeof path, "%s/%s", dir, file);
        char *d = slurp(path, &len);
        rev_info ri;
        int (*check)(const u8 *, size_t, const x509 *, const x509 *, s64, rev_info *) = kind[0] == 'o' ? ocsp_check : crl_check;
        int st = check((u8 *)d, len, c, is, now, &ri), w = !strcmp(want, "good") ? REV_GOOD : !strcmp(want, "revoked") ? REV_REVOKED : !strcmp(want, "unknown") ? REV_UNKNOWN : REV_BAD;
        CHECK(st == w, "%s: expected %s, got %d", file, want, st);
        if (st == w) printf("   ok %-28s -> %s\n", file, want);
        if (st == REV_REVOKED) CHECK(ri.when < now && ri.when > now - 10 * 86400 && (ri.reason == 1 || kind[0] == 'c'), "%s: when and why (%d)", file, ri.reason);
        srand(7);
        for (int i = 0; i < (len > 5000 ? 1500 : 6000); i++, tried++) {
            size_t n = i % 5 == 0 ? (size_t)rand() % (len + 1) : len;
            u8 *m = malloc(n ? n : 1);
            memcpy(m, d, n);
            for (int k = rand() % 4; n && k >= 0; k--) { size_t at = (size_t)rand() % n; if (i % 3 == 0 && at > 90) at %= 90; m[at] = rand() % 3 ? (u8)(m[at] ^ 1 << rand() % 8) : (u8)rand(); }
            int same = n == len && !memcmp(m, d, n), r = check(m, n, c, is, now, &ri);
            if (!same && r != REV_BAD && r != w) wrong++;
            free(m);
        }
        free(d); x509_delete(c); x509_delete(is);
        nrev++;
    }
    if (f) fclose(f);
    CHECK(nrev >= 22 && !wrong, "revocation: %d cases, %d damaged answers changed the result", nrev, wrong);
    printf("   ok revocation: %d answers, %ld damaged ones\n", nrev, tried);

    /* a closer look at one certificate */
    x509 *c = load_cert(dir, "leaf-ec.pem");
    char buf[256];
    CHECK(c && c->version == 3 && c->key_type == KEY_EC && c->curve == EC_P256 && c->has_san && !c->is_ca, "leaf-ec fields");
    if (c) {
        x509_name_string(&c->subject, buf, sizeof buf);
        CHECK(!strcmp(buf, "CN=portals-tls.example, O=Portals Test, C=CH"), "subject string: %s", buf);
        x509_name_string(&c->issuer, buf, sizeof buf);
        CHECK(!strcmp(buf, "CN=Portals Test Intermediate EC, O=Portals Test, C=CH"), "issuer string: %s", buf);
        CHECK(c->has_ku && (c->ku & KU_DIGITAL_SIGNATURE) && c->eku_server, "key usage / eku");
        x509_time_string(c->not_after, buf);
        printf("   leaf-ec valid until %s\n", buf);
        x509_delete(c);
    }
    /* the PEM private keys of mkcerts.py */
    const char *keys[] = { "leaf-rsa.key", "leaf-ec.key", "leaf-p384.key", "leaf-rsa4096.key" };
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, keys[i]);
        char *k = slurp(path, &len);
        tls_privkey pk;
        CHECK(k && privkey_parse_pem(&pk, k, len) == 0, "private key %s", keys[i]);
        free(k);
        privkey_free(&pk);
    }
    /* the Mozilla bundle: every root parses */
    if (argc > 2) {
        pem = slurp(argv[2], &len);
        x509_store moz;
        x509_store_init(&moz);
        int blocks = 0;
        for (char *p = pem; p && (p = strstr(p, "-----BEGIN CERTIFICATE-----")); p++) blocks++;
        int n = pem ? x509_store_add_pem(&moz, pem, len) : 0;
        CHECK(n == blocks && n > 100, "Mozilla roots: %d of %d parsed", n, blocks);
        int selfsig = 0, rsa = 0, ecn = 0;
        for (int i = 0; i < moz.n; i++) {
            if (moz.certs[i]->key_type == KEY_RSA) rsa++;
            if (moz.certs[i]->key_type == KEY_EC) ecn++;
            if (!x509_signed_by(moz.certs[i], moz.certs[i])) selfsig++;
        }
        printf("   Mozilla bundle: %d roots (%d RSA, %d EC), %d self-signatures verified (SHA-1 ones are refused by policy)\n",
               moz.n, rsa, ecn, selfsig);
        CHECK(selfsig > moz.n * 8 / 10, "most root self-signatures verify (%d of %d)", selfsig, moz.n);
        x509_store_free(&moz);
        free(pem);
    }
    x509_store_free(&roots);
    printf("== x509: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
