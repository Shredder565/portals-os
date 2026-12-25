/*
 * cfb.h - reads compound files ([MS-CFB]: the container of .msi files) from memory. Only what an installer database needs:
 * the streams right under the root. The file is untrusted: every sector number and size is checked, chains cannot loop
 * (their length is bounded by the number of sectors). Fuzzed on the build machine: tests/msi/msitest.py.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint16_t name[32]; int nlen; uint32_t start; uint64_t size; } cfb_stream;
typedef struct {
    const uint8_t *d; uint64_t n;
    int shift; uint32_t nsect;                             /* sector size as a power of two; sectors in the file */
    uint32_t *fat; uint32_t nfat;
    uint32_t *mfat; uint32_t nmfat;                        /* small streams: 64-byte pieces of the root's stream */
    uint8_t *mini; uint64_t nmini;
    cfb_stream *s; int ns;
} cfb;

static uint32_t cfb32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t cfb16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static const uint8_t *cfb_sect(const cfb *c, uint32_t i) { return i < c->nsect ? c->d + ((uint64_t)(i + 1) << c->shift) : NULL; }
static void cfb_free(cfb *c) { free(c->fat); free(c->mfat); free(c->mini); free(c->s); memset(c, 0, sizeof *c); }

/* the bytes of a chain of large sectors; NULL if it is broken */
static uint8_t *cfb_chain(const cfb *c, uint32_t at, uint64_t size)
{
    const uint64_t ss = 1ull << c->shift;
    if (size > (uint64_t)c->nsect << c->shift) return NULL;
    uint8_t *b = (uint8_t *)malloc((size_t)size + 1);
    if (!b) return NULL;
    for (uint64_t o = 0; o < size; o += ss) {
        const uint8_t *s = cfb_sect(c, at);
        if (!s || at >= c->nfat) { free(b); return NULL; }
        const uint64_t k = size - o < ss ? size - o : ss;
        memcpy(b + o, s, (size_t)k);
        at = c->fat[at];
    }
    return b;
}
static uint64_t cfb_chainlen(const cfb *c, uint32_t at) { uint64_t n = 0; while (at < c->nfat && at < c->nsect && n <= c->nsect) { n++; at = c->fat[at]; } return n > c->nsect ? 0 : n << c->shift; }

static int cfb_open(cfb *c, const uint8_t *d, uint64_t n)
{
    static const uint8_t sig[8] = { 0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1 };
    memset(c, 0, sizeof *c);
    if (n < 1024 || memcmp(d, sig, 8) || cfb16(d + 28) != 0xFFFE) return -1;
    c->d = d; c->n = n; c->shift = (int)cfb16(d + 30);
    if ((c->shift != 9 && c->shift != 12) || cfb16(d + 32) != 6) return -1;
    const uint64_t ss = 1ull << c->shift;
    if (n < 2 * ss) return -1;
    const uint64_t cnt = (n - ss) >> c->shift;
    if (cnt > 0x7FFFFFFF) return -1;
    c->nsect = (uint32_t)cnt;
    /* the allocation table: its sectors are listed in the header and in a chain of list sectors */
    const uint32_t nf = cfb32(d + 44), per = (uint32_t)(ss / 4);
    if (!nf || nf > c->nsect || (uint64_t)nf * per > 0x40000000u) return -1;
    c->fat = (uint32_t *)malloc((size_t)nf * ss);
    if (!c->fat) return -1;
    uint32_t got = 0, list = cfb32(d + 68), guard = 0;
    const uint8_t *l = d + 76; uint32_t ln = 109;
    while (got < nf) {
        for (uint32_t i = 0; i < ln && got < nf; i++) {
            const uint8_t *s = cfb_sect(c, cfb32(l + 4 * i));
            if (!s) goto bad;
            for (uint32_t k = 0; k < per; k++) c->fat[got * per + k] = cfb32(s + 4 * k);
            got++;
        }
        if (got >= nf) break;
        if (!(l = cfb_sect(c, list)) || ++guard > c->nsect) goto bad;
        ln = per - 1; list = cfb32(l + 4 * ln);
    }
    c->nfat = nf * per;
    /* the directory */
    const uint64_t dl = cfb_chainlen(c, cfb32(d + 48));
    if (!dl || dl > 64u << 20) goto bad;
    uint8_t *dir = cfb_chain(c, cfb32(d + 48), dl);
    if (!dir) goto bad;
    const uint32_t ne = (uint32_t)(dl / 128);
    if (dir[66] != 5) { free(dir); goto bad; }                 /* the root storage */
    c->s = (cfb_stream *)calloc(ne + 1, sizeof *c->s);
    uint32_t *st = (uint32_t *)malloc(((size_t)ne + 1) * 4); uint8_t *seen = (uint8_t *)calloc(ne + 1, 1);
    int ok = c->s && st && seen;
    if (ok) {                                                /* the tree of names under the root */
        uint32_t sp = 0, id = cfb32(dir + 76);
        if (id < ne) { st[sp++] = id; seen[id] = 1; }
        while (sp) {
            const uint8_t *e = dir + 128 * (size_t)st[--sp];
            const uint32_t kids[2] = { cfb32(e + 68), cfb32(e + 72) };
            for (int k = 0; k < 2; k++) if (kids[k] < ne && !seen[kids[k]]) { seen[kids[k]] = 1; st[sp++] = kids[k]; }
            const uint32_t nl = cfb16(e + 64);
            if (e[66] != 2 || nl < 2 || nl > 64) continue;
            cfb_stream *s = &c->s[c->ns++];
            s->nlen = (int)nl / 2 - 1;
            for (int k = 0; k < s->nlen; k++) s->name[k] = (uint16_t)cfb16(e + 2 * k);
            s->start = cfb32(e + 116); s->size = cfb32(e + 120) | (c->shift == 12 ? (uint64_t)cfb32(e + 124) << 32 : 0);
            if (s->size > n) c->ns--;
        }
        c->nmini = cfb32(dir + 120);
        if (c->nmini) { c->mini = cfb_chain(c, cfb32(dir + 116), c->nmini); if (!c->mini) c->nmini = 0; }
    }
    free(st); free(seen); free(dir);
    if (!ok) goto bad;
    const uint64_t ml = cfb_chainlen(c, cfb32(d + 60));
    if (ml) {
        uint8_t *b = cfb_chain(c, cfb32(d + 60), ml);
        if (b && (c->mfat = (uint32_t *)malloc((size_t)ml))) { c->nmfat = (uint32_t)(ml / 4); for (uint32_t i = 0; i < c->nmfat; i++) c->mfat[i] = cfb32(b + 4 * (size_t)i); }
        free(b);
    }
    return 0;
bad:
    cfb_free(c);
    return -1;
}
/* a stream's bytes (malloc'd), NULL if it is damaged */
static uint8_t *cfb_read(const cfb *c, const cfb_stream *s)
{
    if (s->size >= 4096) return cfb_chain(c, s->start, s->size);
    if (s->size > c->nmini) return NULL;
    uint8_t *b = (uint8_t *)malloc((size_t)s->size + 1);
    uint32_t at = s->start;
    for (uint64_t o = 0; b && o < s->size; o += 64) {
        const uint64_t k = s->size - o < 64 ? s->size - o : 64;
        if (at >= c->nmfat || ((uint64_t)at << 6) + k > c->nmini) { free(b); return NULL; }
        memcpy(b + o, c->mini + ((size_t)at << 6), (size_t)k);
        at = c->mfat[at];
    }
    return b;
}
