/* test_pkcs12.c DIR [N] - PKCS #12 files of OpenSSL (mkpfx.sh) read, with wrong passwords, and N damaged copies of each. Half of the
 * damaged ones are read without the MAC being right (P12_TEST), so that the readers behind it see them too. */
#define _GNU_SOURCE
#include "../../../net/tls/pkcs12.h"
extern int pkcs12_no_mac_for_tests;
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static u8 *slurp(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); if (!f) return NULL; u8 *b = malloc(1 << 20); *n = fread(b, 1, 1 << 20, f); fclose(f); return b; }
static size_t to16(const char *s, u16 *o)
{
    size_t n = 0;
    for (const u8 *p = (const u8 *)s; *p; ) {
        if (*p < 0x80) o[n++] = *p++;
        else if (*p < 0xE0) { o[n++] = (u16)((p[0] & 31) << 6 | (p[1] & 63)); p += 2; }
        else { o[n++] = (u16)((p[0] & 15) << 12 | (p[1] & 63) << 6 | (p[2] & 63)); p += 3; }
    }
    return n;
}
static u32 rnd_state = 12345;
static u32 rnd(void) { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 17; rnd_state ^= rnd_state << 5; return rnd_state; }
int main(int argc, char **argv)
{
    char path[600], line[400];
    long n = argc > 2 ? atol(argv[2]) : 3000, tried = 0, accepted = 0;
    snprintf(path, sizeof path, "%s/list.txt", argv[1]);
    FILE *f = fopen(path, "r");
    if (!f) { printf("FAIL no %s\n", path); return 1; }
    int files = 0;
    while (fgets(line, sizeof line, f)) {
        char *name = line, *pw = strchr(line, '|'), *q;
        int keys, certs, want;
        *pw++ = 0; q = strchr(pw, '|'); *q++ = 0;
        if (sscanf(q, "%d|%d|%d", &keys, &certs, &want) != 3) return 1;
        snprintf(path, sizeof path, "%s/%s", argv[1], name);
        size_t len;
        u8 *b = slurp(path, &len);
        u16 w[64];
        size_t wn = to16(pw, w);
        pkcs12 p;
        int r = pkcs12_parse(&p, b, len, w, wn);
        files++;
        CHECK(r == want, "%s: %d, not %d", name, r, want);
        if (r == P12_OK) {
            CHECK(p.nkeys == keys && p.ncerts == certs, "%s: %d keys, %d certificates", name, p.nkeys, p.ncerts);
            for (int i = 0; i < p.nkeys; i++) {
                tls_privkey k;
                int m = 0;
                CHECK(!privkey_parse(&k, p.keys[i].der, p.keys[i].n), "%s: the key cannot be read", name);
                for (int j = 0; j < p.ncerts; j++) m += privkey_matches(&k, p.certs[j].x) && p.certs[j].a.idn && p.certs[j].a.idn == p.keys[i].a.idn && !memcmp(p.certs[j].a.id, p.keys[i].a.id, (size_t)p.keys[i].a.idn);
                CHECK(m == 1, "%s: the key belongs to %d certificates", name, m);
                privkey_free(&k);
            }
            if (!strcmp(name, "rsa.pfx")) CHECK(p.certs[0].a.namen == 10 && p.certs[0].a.name[0] == 'C' && p.certs[0].a.name[9] == 'A', "%s: friendly name", name);
            pkcs12_free(&p);
            u16 bad[66];
            memcpy(bad, w, wn * 2); bad[wn] = 'x';
            CHECK(pkcs12_parse(&p, b, len, bad, wn + 1) == P12_E_PASSWORD, "%s: a wrong password", name);
            if (wn) CHECK(pkcs12_parse(&p, b, len, bad, wn - 1) == P12_E_PASSWORD, "%s: a short password", name);
        }
        for (long i = 0; i < n; i++) {
            u8 *d = malloc(len + 1);
            size_t dl = len;
            memcpy(d, b, len);
            u32 how = rnd() % 5, at = rnd() % (u32)len;
            if (how == 0) dl = at;
            else for (u32 k = 0; k <= rnd() % 3; k++) d[k ? rnd() % len : i & 1 ? at % 80 : at] = (u8)rnd();
            u8 *e = malloc(dl ? dl : 1);                 /* its exact size: reading outside is found */
            memcpy(e, d, dl);
            pkcs12_no_mac_for_tests = (int)(i & 2);
            if (!pkcs12_parse(&p, e, dl, w, wn)) { accepted++; for (int k = 0; k < p.nkeys; k++) { tls_privkey pk; if (!privkey_parse(&pk, p.keys[k].der, p.keys[k].n)) privkey_free(&pk); } pkcs12_free(&p); }
            tried++;
            free(d); free(e);
        }
        pkcs12_no_mac_for_tests = 0;
        free(b);
    }
    CHECK(files >= 10, "only %d files", files);
    printf("== pkcs12: %d files, %d checks, %ld damaged files (%ld still readable), %d failed\n", files, checks, tried, accepted, fails);
    return fails != 0;
}
