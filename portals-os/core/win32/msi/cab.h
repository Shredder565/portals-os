/*
 * cab.h - reads cabinet files ([MS-CAB]): stored, MSZIP and LZX folders, cabinets split over several files. Quantum is not
 * read (nothing makes it any more). The input is untrusted: all reads are bounded, output goes through a window of fixed
 * size, block and file sizes are checked against the headers, checksums are verified. Fuzzed: tests/msi/msitest.py.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { CAB_OK, CAB_BAD, CAB_METHOD, CAB_NOMEM, CAB_STOP, CAB_NEXT };       /* CAB_NEXT: the next cabinet of the set is missing */
typedef struct {
    void *ctx;
    /* a file begins: 0 skips it, 1 takes it, < 0 stops everything */
    int (*begin)(void *ctx, const char *name, int utf8, uint32_t size, uint32_t dostime, uint32_t attr);
    int (*data)(void *ctx, const uint8_t *p, uint32_t n);  /* 0 stops everything */
    int (*end)(void *ctx);                                  /* 0 stops everything */
    /* the next cabinet of a set by name: 0 if there is none; the bytes stay valid until the end */
    int (*next)(void *ctx, const char *name, const uint8_t **p, uint64_t *n);
} cab_sink;

#define LZX_MAIN 656                                       /* 256 + 8 * 50 (window of 2 MB) */
#define LZX_LEN 249
typedef struct { const uint8_t *p, *e; uint32_t b; int n, over; } cab_bits;          /* over: bits taken past the end */

typedef struct {
    int wbits, ok_header; uint32_t wsize, wpos; uint8_t *win;
    uint32_t r0, r1, r2; int intel; uint32_t isize, icount, frames;
    int type; uint32_t left;                               /* the block being read */
    uint8_t mainl[LZX_MAIN + 64], lenl[LZX_LEN + 64], alil[8];
    int16_t maint[1 << 12][2], lent[1 << 12][2]; int have_main, have_len;            /* binary trees: child or ~symbol */
    int16_t alit[256][2];
    uint8_t *raw; uint32_t rawat;
} lzx;

typedef struct { const uint8_t *d; uint64_t n; uint32_t nfold, nfile, foldat, fileat, setid, idx; int rh, rf, rd; const char *next; } cab_hdr;
static uint32_t cab32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t cab16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static const char *cab_str(const uint8_t *d, uint64_t n, uint64_t *at) { const uint64_t a = *at; uint64_t i = a; while (i < n && d[i] && i - a < 256) i++; if (i >= n || d[i]) return NULL; *at = i + 1; return (const char *)d + a; }

static int cab_header(cab_hdr *c, const uint8_t *d, uint64_t n)
{
    memset(c, 0, sizeof *c);
    if (n < 36 || memcmp(d, "MSCF", 4) || d[25] != 1) return CAB_BAD;
    c->d = d; c->n = cab32(d + 8) >= 36 && cab32(d + 8) < n ? cab32(d + 8) : n;
    c->fileat = cab32(d + 16); c->nfold = cab16(d + 26); c->nfile = cab16(d + 28); c->setid = cab16(d + 32); c->idx = cab16(d + 34);
    const uint32_t fl = cab16(d + 30);
    uint64_t at = 36;
    if (fl & 4) { if (n < 40) return CAB_BAD; c->rh = (int)cab16(d + 36); c->rf = d[38]; c->rd = d[39]; at = 40 + (uint64_t)c->rh; if (c->rh > 60000) return CAB_BAD; }
    if (fl & 1) if (!cab_str(d, c->n, &at) || !cab_str(d, c->n, &at)) return CAB_BAD;
    if (fl & 2) if (!(c->next = cab_str(d, c->n, &at)) || !cab_str(d, c->n, &at)) return CAB_BAD;
    c->foldat = (uint32_t)at;
    if (!c->nfold || !c->nfile || at + (uint64_t)c->nfold * (uint64_t)(8 + c->rf) > c->n || c->fileat < 36 || c->fileat >= c->n) return CAB_BAD;
    return CAB_OK;
}
static uint32_t cab_sum(const uint8_t *p, uint32_t n, uint32_t s) { while (n >= 4) { s ^= cab32(p); p += 4; n -= 4; } uint32_t v = 0; if (n > 2) v |= (uint32_t)*p++ << 16; if (n > 1) v |= (uint32_t)*p++ << 8; if (n) v |= *p; return s ^ v; }

/* ---- Huffman codes as binary trees, read bit by bit (from the top) ---------- */
static int cab_tree(int16_t (*t)[2], int cap, const uint8_t *len, int n, int *has)     /* 0: impossible lengths */
{
    int cnt[17] = { 0 }, used = 0; uint32_t next[18], code = 0;
    *has = 0;
    for (int i = 0; i < n; i++) if (len[i]) { cnt[len[i]]++; used++; }
    if (!used) return 1;                                    /* no code at all: only wrong if something wants to read one */
    for (int l = 1; l <= 16; l++) { code = (code + (uint32_t)(l > 1 ? cnt[l - 1] : 0)) << 1; next[l] = code; if (code + (uint32_t)cnt[l] > 1u << l) return 0; }
    if (code + (uint32_t)cnt[16] != 1u << 16) return 0;                             /* incomplete */
    int nn = 1; t[0][0] = t[0][1] = 0;
    for (int l = 1; l <= 16; l++) for (int i = 0; i < n; i++) if (len[i] == l) {
        const uint32_t c = next[l]++; int at = 0;
        for (int b = l - 1; b >= 0; b--) {
            const int k = (int)(c >> b & 1);
            if (!b) { t[at][k] = (int16_t)~i; break; }
            if (t[at][k] <= 0) { if (t[at][k] < 0 || nn >= cap) return 0; t[nn][0] = t[nn][1] = 0; t[at][k] = (int16_t)nn++; }
            at = t[at][k];
        }
    }
    *has = 1;
    return 1;
}
/* LZX: 16-bit little-endian words, bits from the top. Three words past the end read as zero (the encoder may leave them out) */
static uint32_t lzx_bits(cab_bits *b, int n)
{
    uint32_t v = 0;
    while (n) {
        if (!b->n) { if (b->e - b->p >= 2) { b->b = cab16(b->p); b->p += 2; } else { b->b = 0; b->over++; } b->n = 16; }
        const int k = n < b->n ? n : b->n;
        v = v << k | (b->b >> (b->n - k) & ((1u << k) - 1));
        b->n -= k; n -= k;
    }
    return v;
}
static int lzx_sym(cab_bits *b, int16_t (*t)[2]) { int at = 0; for (int i = 0; i < 17; i++) { at = t[at][lzx_bits(b, 1)]; if (at < 0) return ~at; if (!at) return -1; } return -1; }
static int lzx_lengths(cab_bits *b, uint8_t *len, int from, int to)
{
    uint8_t pl[20]; int16_t t[64][2]; int has;
    for (int i = 0; i < 20; i++) pl[i] = (uint8_t)lzx_bits(b, 4);
    if (!cab_tree(t, 64, pl, 20, &has) || !has) return 0;
    for (int i = from; i < to; ) {
        const int s = lzx_sym(b, t);
        if (s < 0 || b->over > 3) return 0;
        int run, v = 0;
        if (s == 17) run = (int)lzx_bits(b, 4) + 4; else if (s == 18) run = (int)lzx_bits(b, 5) + 20;
        else if (s == 19) { run = (int)lzx_bits(b, 1) + 4; const int z = lzx_sym(b, t); if (z < 0 || z > 16) return 0; v = (len[i] - z + 17) % 17; }
        else { len[i] = (uint8_t)((len[i] - s + 17) % 17); i++; continue; }
        while (run-- && i < to) len[i++] = (uint8_t)v;       /* (a run may end with the table: seen in real files) */
    }
    return 1;
}
static lzx *lzx_new(int wbits)
{
    if (wbits < 15 || wbits > 21) return NULL;
    lzx *z = (lzx *)calloc(1, sizeof *z);
    if (!z) return NULL;
    z->wbits = wbits; z->wsize = 1u << wbits; z->r0 = z->r1 = z->r2 = 1;
    if (!(z->win = (uint8_t *)calloc(1, z->wsize))) { free(z); return NULL; }
    return z;
}
static int lzx_slots(int wbits) { static const uint8_t s[7] = { 30, 32, 34, 36, 38, 42, 50 }; return s[wbits - 15]; }
/* one block of the cabinet: 32768 bytes of output (less only at the end) */
static int lzx_block(lzx *z, const uint8_t *in, uint32_t ni, uint8_t *out, uint32_t no)
{
    cab_bits b = { in, in + ni, 0, 0, 0 };
    if (!z->ok_header) { z->ok_header = 1; if ((z->intel = (int)lzx_bits(&b, 1))) { z->isize = lzx_bits(&b, 16) << 16; z->isize |= lzx_bits(&b, 16); } }
    uint32_t o = 0;
    const uint32_t mask = z->wsize - 1;
    while (o < no) {
        if (!z->left) {
            z->type = (int)lzx_bits(&b, 3); z->left = lzx_bits(&b, 16) << 8; z->left |= lzx_bits(&b, 8);
            if (b.over > 3 || !z->left) return 0;
            if (z->type == 1 || z->type == 2) {
                int has;
                if (z->type == 2) { for (int i = 0; i < 8; i++) z->alil[i] = (uint8_t)lzx_bits(&b, 3); if (!cab_tree(z->alit, 256, z->alil, 8, &has) || !has) return 0; }
                const int nm = 256 + 8 * lzx_slots(z->wbits);
                if (!lzx_lengths(&b, z->mainl, 0, 256) || !lzx_lengths(&b, z->mainl, 256, nm) || !cab_tree(z->maint, 1 << 12, z->mainl, nm, &z->have_main) || !z->have_main) return 0;
                if (!lzx_lengths(&b, z->lenl, 0, LZX_LEN) || !cab_tree(z->lent, 1 << 12, z->lenl, LZX_LEN, &z->have_len)) return 0;
            } else if (z->type == 3) {
                if (b.n == 16) b.n = 0; else if (!b.n) { if (b.e - b.p < 2) return 0; b.p += 2; } else b.n = 0;       /* to a 16-bit border; exactly on one, a whole word is skipped */
                if (b.e - b.p < 12) return 0;
                z->r0 = cab32(b.p); z->r1 = cab32(b.p + 4); z->r2 = cab32(b.p + 8); b.p += 12;
                z->rawat = z->left;
            } else return 0;
        }
        uint32_t run = z->left < no - o ? z->left : no - o;
        z->left -= run;
        if (z->type == 3) {
            if ((uint32_t)(b.e - b.p) < run) return 0;
            for (uint32_t i = 0; i < run; i++) z->win[(z->wpos + i) & mask] = out[o + i] = b.p[i];
            b.p += run; b.n = 0; z->wpos += run; o += run;
            if (!z->left && z->rawat & 1) { z->rawat = 0; if (b.p < b.e) b.p++; }          /* the byte that makes an odd stored block even */
            continue;
        }
        while (run) {
            const int s = lzx_sym(&b, z->maint);
            if (s < 0 || b.over > 3) return 0;
            if (s < 256) { z->win[z->wpos++ & mask] = out[o++] = (uint8_t)s; run--; continue; }
            uint32_t len = (uint32_t)(s - 256) & 7, slot = (uint32_t)(s - 256) >> 3, off;
            if (len == 7) { if (!z->have_len) return 0; const int k = lzx_sym(&b, z->lent); if (k < 0) return 0; len += (uint32_t)k; }
            len += 2;
            if (slot < 3) { if (!slot) off = z->r0; else if (slot == 1) { off = z->r1; z->r1 = z->r0; z->r0 = off; } else { off = z->r2; z->r2 = z->r0; z->r0 = off; } }
            else {
                const int ex = slot < 4 ? 0 : slot < 36 ? (int)(slot >> 1) - 1 : 17;
                const uint32_t base = slot < 4 ? slot : slot < 36 ? (2u + (slot & 1)) << ex : (slot - 34) << 17;
                uint32_t v;
                if (z->type == 2 && ex >= 3) { v = lzx_bits(&b, ex - 3) << 3; const int a = lzx_sym(&b, z->alit); if (a < 0) return 0; v |= (uint32_t)a; } else v = lzx_bits(&b, ex);
                off = base + v - 2;
                z->r2 = z->r1; z->r1 = z->r0; z->r0 = off;
            }
            if (!off || off > z->wsize || len > run) return 0;                     /* a match does not cross a block or a frame */
            for (; len; len--, run--) { const uint8_t c = z->win[(z->wpos - off) & mask]; z->win[z->wpos++ & mask] = c; out[o++] = c; }
        }
    }
    if (b.over > 3) return 0;
    /* the targets of x86 calls were made absolute */
    if (z->intel && z->isize && z->frames < 32768 && no > 10) {
        for (uint32_t i = 0; i < no - 10; i++) if (out[i] == 0xE8) {
            const int32_t at = (int32_t)(z->icount + i), v = (int32_t)cab32(out + i + 1);
            if (v >= -at && v < (int32_t)z->isize) { const uint32_t r = (uint32_t)(v >= 0 ? v - at : v + (int32_t)z->isize); for (int k = 0; k < 4; k++) out[i + 1 + (uint32_t)k] = (uint8_t)(r >> (8 * k)); }
            i += 4;
        }
    }
    z->icount += no; z->frames++;
    return 1;
}
static void lzx_free(lzx *z) { if (z) { free(z->win); free(z); } }

/* ---- MSZIP: "CK" and raw deflate per block; the 32 KB before a block are its history --------- */
typedef struct { const uint8_t *p, *e; uint32_t b; int n, bad; } zbits;
static uint32_t z_bits(zbits *z, int n) { while (z->n < n) { uint32_t c = 0; if (z->p < z->e) c = *z->p++; else z->bad++; z->b |= c << z->n; z->n += 8; } const uint32_t v = z->b & ((1u << n) - 1); z->b >>= n; z->n -= n; return v; }
typedef struct { uint16_t cnt[16], sym[288]; } ztab;
static int z_build(ztab *t, const uint8_t *l, int n) { uint16_t off[16]; memset(t->cnt, 0, sizeof t->cnt); for (int i = 0; i < n; i++) t->cnt[l[i]]++; if (t->cnt[0] == n) return 0; int left = 1; for (int i = 1; i < 16; i++) { left <<= 1; left -= t->cnt[i]; if (left < 0) return -1; } off[1] = 0; for (int i = 1; i < 15; i++) off[i + 1] = (uint16_t)(off[i] + t->cnt[i]); for (int i = 0; i < n; i++) if (l[i]) t->sym[off[l[i]]++] = (uint16_t)i; return left; }
static int z_sym(zbits *z, const ztab *t) { int code = 0, first = 0, ix = 0; for (int l = 1; l < 16; l++) { code |= (int)z_bits(z, 1); const int c = t->cnt[l]; if (code - c < first) return t->sym[ix + code - first]; ix += c; first = (first + c) << 1; code <<= 1; } return -1; }
/* out: 32768 bytes of history (hist of them valid), then room for `no` bytes. 1 = exactly no bytes came out */
static int z_inflate(const uint8_t *in, uint32_t ni, uint8_t *out, uint32_t hist, uint32_t no)
{
    static const uint16_t lb[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 }, db[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const uint8_t le[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 }, de[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 }, ord[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    zbits z = { in, in + ni, 0, 0, 0 };
    uint8_t *o = out + 32768; uint32_t n = 0;
    for (int last = 0; !last; ) {
        last = (int)z_bits(&z, 1);
        const uint32_t type = z_bits(&z, 2);
        if (z.bad || type == 3) return 0;
        if (!type) {
            z.b = 0; z.n = 0;
            if (z.e - z.p < 4) return 0;
            const uint32_t l = cab16(z.p); if ((l ^ 0xFFFF) != cab16(z.p + 2)) return 0;
            z.p += 4;
            if ((uint32_t)(z.e - z.p) < l || l > no - n) return 0;
            memcpy(o + n, z.p, l); z.p += l; n += l;
            continue;
        }
        uint8_t l[320]; ztab lt, dt;
        if (type == 1) { for (int i = 0; i < 288; i++) l[i] = (uint8_t)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8); z_build(&lt, l, 288); memset(l, 5, 30); z_build(&dt, l, 30); }
        else {
            const int hl = (int)z_bits(&z, 5) + 257, hd = (int)z_bits(&z, 5) + 1, hc = (int)z_bits(&z, 4) + 4;
            if (hl > 286 || hd > 30) return 0;
            memset(l, 0, 19); for (int i = 0; i < hc; i++) l[ord[i]] = (uint8_t)z_bits(&z, 3);
            if (z_build(&lt, l, 19)) return 0;
            for (int i = 0; i < hl + hd; ) {
                const int s = z_sym(&z, &lt); if (s < 0 || z.bad) return 0;
                if (s < 16) { l[i++] = (uint8_t)s; continue; }
                int v = 0, r; if (s == 16) { if (!i) return 0; v = l[i - 1]; r = 3 + (int)z_bits(&z, 2); } else r = s == 17 ? 3 + (int)z_bits(&z, 3) : 11 + (int)z_bits(&z, 7);
                if (i + r > hl + hd) return 0;
                while (r--) l[i++] = (uint8_t)v;
            }
            if (!l[256]) return 0;
            uint8_t dl[32]; memcpy(dl, l + hl, (size_t)hd);
            int r = z_build(&lt, l, hl); if (r < 0 || (r && hl - lt.cnt[0] != 1)) return 0;
            r = z_build(&dt, dl, hd); if (r < 0 || (r && hd - dt.cnt[0] != 1)) return 0;
        }
        for (;;) {
            int s = z_sym(&z, &lt);
            if (s < 0 || z.bad > 4) return 0;
            if (s < 256) { if (n >= no) return 0; o[n++] = (uint8_t)s; continue; }
            if (s == 256) break;
            s -= 257; if (s >= 29) return 0;
            const uint32_t len = lb[s] + z_bits(&z, le[s]); const int d = z_sym(&z, &dt); if (d < 0 || d >= 30) return 0;
            const uint32_t off = db[d] + z_bits(&z, de[d]);
            if (off > n + hist || len > no - n) return 0;
            for (uint32_t i = 0; i < len; i++, n++) o[n] = o[(ptrdiff_t)n - (ptrdiff_t)off];
        }
        if (z.bad > 4) return 0;
    }
    return n == no;
}

/* ---- all files of a cabinet, folder by folder --------------------------------- */
typedef struct { cab_hdr c; const cab_sink *s; int comp; lzx *z; uint8_t *out; uint32_t hist; uint64_t at; uint32_t blocks; uint8_t *join; uint32_t *took; } cab_fold;
/* the next block of the folder; *n: its size (0 at the end) */
static int cab_next_block(cab_fold *f, uint32_t *n)
{
    uint32_t have = 0;                                      /* compressed bytes joined so far (a block split between cabinets) */
    *n = 0;
    for (;;) {
        if (!f->blocks) {                                   /* does the folder go on in the next cabinet? */
            if (!f->c.next || !f->s->next || !*f->took) { if (have) return CAB_NEXT; return CAB_OK; }
            const uint8_t *p; uint64_t np; cab_hdr h; const uint32_t set = f->c.setid, idx = f->c.idx;
            if (!f->s->next(f->s->ctx, f->c.next, &p, &np)) return CAB_NEXT;
            if (cab_header(&h, p, np) || h.setid != set || h.idx != idx + 1) return CAB_BAD;
            f->c = h; f->at = cab32(p + h.foldat); f->blocks = cab16(p + h.foldat + 4);
            if ((int)cab16(p + h.foldat + 6) != f->comp || !f->blocks) return CAB_BAD;
            /* and on into the one after that only if this is its last folder and some file says so */
            *f->took = 0;
            if (h.nfold == 1) { uint64_t a = h.fileat; for (uint32_t i = 0; i < h.nfile && a + 16 < h.n; i++) { const uint32_t w = cab16(p + a + 8); if (w == 0xFFFE || w == 0xFFFF) *f->took = 1; a += 16; if (!cab_str(p, h.n, &a)) break; } }
        }
        const cab_hdr *c = &f->c;
        if (f->at + 8 + (uint64_t)c->rd > c->n) return CAB_BAD;
        const uint8_t *q = c->d + f->at; const uint32_t sum = cab32(q), nc = cab16(q + 4), nu = cab16(q + 6);
        const uint8_t *p = q + 8 + c->rd;
        if ((uint64_t)(p - c->d) + nc > c->n || nu > 32768 || have + nc > 32768 + 6144) return CAB_BAD;
        if (sum && cab_sum(q + 4, 4 + (uint32_t)c->rd, cab_sum(p, nc, 0)) != sum) return CAB_BAD;
        f->at += 8 + (uint64_t)c->rd + nc; f->blocks--;
        if (!nu || have) { memcpy(f->join + have, p, nc); have += nc; if (!nu) continue; }       /* (uncompressed size 0: the rest is in the next cabinet) */
        const uint8_t *in = have ? f->join : p; const uint32_t ni = have ? have : nc;
        uint8_t *o = f->out + 32768;
        if ((f->comp & 15) == 0) { if (ni != nu) return CAB_BAD; memcpy(o, in, nu); }
        else if ((f->comp & 15) == 1) {
            if (ni < 2 || in[0] != 'C' || in[1] != 'K' || !z_inflate(in + 2, ni - 2, f->out, f->hist, nu)) return CAB_BAD;
        } else if (!lzx_block(f->z, in, ni, o, nu)) return CAB_BAD;
        *n = nu;
        return CAB_OK;
    }
}
static int cab_extract(const uint8_t *d, uint64_t n, const cab_sink *s)
{
    cab_hdr c;
    int r = cab_header(&c, d, n);
    if (r) return r;
    uint8_t *out = (uint8_t *)malloc(65536), *join = (uint8_t *)malloc(32768 + 6144);
    if (!out || !join) { free(out); free(join); return CAB_NOMEM; }
    for (uint32_t fi = 0; fi < c.nfold && !r; fi++) {
        const uint8_t *fo = d + c.foldat + fi * (uint32_t)(8 + c.rf);
        uint32_t took = 0;
        cab_fold f; memset(&f, 0, sizeof f);
        f.c = c; f.s = s; f.out = out; f.join = join; f.at = cab32(fo); f.blocks = cab16(fo + 4); f.comp = (int)cab16(fo + 6); f.took = &took;
        const int m = f.comp & 15;
        uint64_t have = 0, avail = 0; uint32_t bn = 0; int opened = 0;                     /* have: the offset of out's block; bn: its size */
        uint64_t a = c.fileat;
        for (uint32_t i = 0; i < c.nfile && !r; i++) {
            if (a + 16 > c.n) { r = CAB_BAD; break; }
            const uint8_t *e = d + a; a += 16;
            const char *name = cab_str(d, c.n, &a);
            if (!name) { r = CAB_BAD; break; }
            const uint32_t size = cab32(e), off = cab32(e + 4), w = cab16(e + 8);
            if (w == 0xFFFD || w == 0xFFFF) continue;                                       /* began in the cabinet before */
            if ((w == 0xFFFE ? c.nfold - 1 : w) != fi) continue;
            took = w == 0xFFFE;
            const int want = s->begin(s->ctx, name, (e[14] & 0x80) != 0, size, cab16(e + 10) << 16 | cab16(e + 12), cab16(e + 14));
            if (want < 0) { r = CAB_STOP; break; }
            if (!want) continue;
            if (m > 3 || m == 2) { r = CAB_METHOD; break; }
            if (!opened) { opened = 1; if (m == 3 && !(f.z = lzx_new(f.comp >> 8 & 31))) { r = CAB_BAD; break; } }
            if (off < have) { r = CAB_BAD; break; }                                         /* files are in order; one cannot begin in a block that is gone */
            uint64_t pos = off; const uint64_t end = pos + size;
            while (pos < end && !r) {
                if (pos >= avail) {
                    if (bn) { memmove(out, out + bn, 32768); f.hist = f.hist + bn > 32768 ? 32768 : f.hist + bn; }
                    have = avail;
                    if ((r = cab_next_block(&f, &bn))) break;
                    if (!bn) { r = CAB_BAD; break; }
                    avail = have + bn;
                    continue;
                }
                const uint64_t k = (end < avail ? end : avail) - pos;
                if (!s->data(s->ctx, out + 32768 + (pos - have), (uint32_t)k)) { r = CAB_STOP; break; }
                pos += k;
            }
            if (!r && !s->end(s->ctx)) r = CAB_STOP;
        }
        lzx_free(f.z);
    }
    free(out); free(join);
    return r;
}
