/* cabtest.c - win32/msi/cab.h and cfb.h on the build machine (msitest.py)
 *   cabtest FILE.cab           lists "name size crc" of every file; "error N" at the end if something is wrong
 *   cabtest -db FILE.msi       lists every table: "table|column=value|..." with strings as they are
 *   cabtest -fuzz N FILES...   damaged copies of cabinets and compound files */
#include "../../win32/msi/msidb.h"
#include "../../win32/msi/cab.h"
#include <stdio.h>
#include <libgen.h>
static uint8_t *load(const char *f, uint64_t *n) { FILE *h = fopen(f, "rb"); if (!h) return NULL; fseek(h, 0, SEEK_END); *n = (uint64_t)ftell(h); rewind(h); uint8_t *b = malloc(*n + 1), *e = NULL; if (b && fread(b, 1, *n, h) == *n) { e = malloc(*n ? *n : 1); memcpy(e, b, *n); } free(b); fclose(h); return e; }
static char dir[1024]; static uint32_t crc; static uint64_t got; static char cur[600]; static uint32_t want; static int quiet; static uint8_t *more[16]; static int nmore;
static uint32_t crc_up(uint32_t c, const uint8_t *p, uint32_t n) { c = ~c; while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); } return ~c; }
static int begin(void *x, const char *n, int u, uint32_t s, uint32_t t, uint32_t a) { (void)x; (void)u; (void)t; (void)a; snprintf(cur, sizeof cur, "%s", n); want = s; crc = 0; got = 0; return !(quiet && s > 300000); }
static int data(void *x, const uint8_t *p, uint32_t n) { (void)x; crc = quiet ? crc ^ p[0] ^ p[n - 1] : crc_up(crc, p, n); got += n; return 1; }
static int end(void *x) { (void)x; if (got != want) abort(); if (!quiet) printf("%s %u %08x\n", cur, want, crc); return 1; }
static int next(void *x, const char *name, const uint8_t **p, uint64_t *n) { char f[1400]; (void)x; if (nmore >= 16 || strchr(name, '/')) return 0; snprintf(f, sizeof f, "%s/%s", dir, name); if (!(more[nmore] = load(f, n))) return 0; *p = more[nmore++]; return 1; }
static const cab_sink sink = { NULL, begin, data, end, next };
static uint64_t seed = 11;
static uint32_t rnd(uint32_t n) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33) % n; }
int main(int c, char **v)
{
    uint64_t n;
    if (!strcmp(v[1], "-db")) {
        uint8_t *b = load(v[2], &n); msidb d; if (!b || db_open(&d, b, n)) { puts("bad"); return 1; }
        for (int i = 0; i < d.nt; i++) { const db_table *t = &d.t[i]; for (uint32_t r = 0; r < t->nr; r++) { printf("%.*s", (int)d.s[t->name].n, d.s[t->name].p); for (int k = 0; k < t->nc; k++) { const uint32_t x = t->v[r * (uint32_t)t->nc + (uint32_t)k]; printf("|"); if (DB_ISBIN(t->c[k])) printf("%s", x ? "<bin>" : ""); else if (DB_ISSTR(t->c[k])) printf("%.*s", (int)d.s[x].n, d.s[x].p ? (const char *)d.s[x].p : ""); else if (x != MSI_NULL) printf("%d", (int)x); } puts(""); } }
        db_close(&d); free(b);
        return 0;
    }
    if (strcmp(v[1], "-fuzz")) {
        uint8_t *b = load(v[1], &n); if (!b) return 2;
        char t[1024]; snprintf(t, sizeof t, "%s", v[1]); snprintf(dir, sizeof dir, "%s", dirname(t));
        const int r = cab_extract(b, n, &sink); if (r) printf("error %d\n", r);
        free(b); while (nmore) free(more[--nmore]);
        return 0;
    }
    quiet = 1; strcpy(dir, "/nonexistent"); int ok = 0;
    for (int r = 0; r < atoi(v[2]); r++) {
        uint8_t *b = load(v[3 + r % (c - 3)], &n); if (!b || n < 64) { free(b); continue; }
        const int cf = b[0] == 0xD0; uint32_t hot = n < 1500 ? (uint32_t)n : 1500;
        for (int k = 1 + (int)rnd(8); k; k--) { const uint32_t at = rnd(3) ? rnd(hot) : rnd((uint32_t)n); if (at > 3) b[at] = (uint8_t)rnd(256); }
        if (!rnd(5)) { n = 1 + rnd((uint32_t)n); uint8_t *q = malloc(n); memcpy(q, b, n); free(b); b = q; }
        if (cf) { cfb x; if (!cfb_open(&x, b, n)) { ok++; for (int i = 0; i < x.ns && i < 40; i++) { uint8_t *s = cfb_read(&x, &x.s[i]); if (s && x.s[i].size) { volatile uint8_t z = s[x.s[i].size - 1]; (void)z; } free(s); } cfb_free(&x); } msidb q; if (!db_open(&q, b, n)) { if (q.nt && q.t[0].nc) { db_newrow(&q.t[0]); db_add(&q, "abc", 3); } db_close(&q); } }
        else {                                                /* the checksums are made to fit now and then, so that the damage gets to the decoders */
            cab_hdr h; if (rnd(2) && !cab_header(&h, b, n)) for (uint32_t i = 0; i < h.nfold; i++) { uint64_t at = cab32(b + h.foldat + i * (uint32_t)(8 + h.rf)); for (uint32_t k = cab16(b + h.foldat + i * (uint32_t)(8 + h.rf) + 4); k && at + 8 < n; k--) { memset(b + at, 0, 4); at += 8 + (uint32_t)h.rd + cab16(b + at + 4); } }
            ok += cab_extract(b, n, &sink) == CAB_OK;
        }
        free(b); while (nmore) free(more[--nmore]);
    }
    printf("%d rounds, %d without an error\n", atoi(v[2]), ok);
}
