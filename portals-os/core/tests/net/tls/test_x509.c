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
                                     "usage", "name-constraints", "hostname", "extension" };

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
