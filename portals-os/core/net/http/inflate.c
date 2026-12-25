/*
 * inflate.c - streaming DEFLATE decoder (see inflate.h).
 *
 * Huffman codes are decoded canonically (the method of Mark Adler's "puff"):
 * per code length, the count of codes and the symbols in order; a symbol is
 * found by reading one bit at a time. Simple and small; fast enough for HTTP
 * bodies (several MB/s). The decoder keeps its state between calls (block
 * type, current tables, a pending match), so output can be taken in pieces;
 * input is pulled through the callback whenever bits are needed. A 32 KB
 * ring keeps the window for back references.
 */
#include "inflate.h"

#define WSIZE 32768
#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30

typedef struct { u16 count[MAXBITS + 1]; u16 symbol[MAXLCODES + 2]; } huff;   /* the fixed table has 288 codes */

enum { S_WRAP_HDR, S_BLOCK_HDR, S_STORED, S_CODES, S_COPY, S_TRAILER, S_DONE, S_ERROR };

struct inflater {
    inflate_pull_fn pull; void *ctx;
    int wrapper, state, last, err;
    u8 in[4096]; int in_pos, in_len, in_eof;
    u64 bitbuf; int bitcnt;
    huff lit, dist;
    u32 stored_left;
    int copy_len, copy_dist;
    u8 win[WSIZE]; u32 wpos; u64 total;
    u32 crc, adler, isize;
};

/* ---- CRC-32 and Adler-32 ---------------------------------------------------------- */
static u32 crc_table[256];
static void crc_init(void)
{
    if (crc_table[1]) return;
    for (u32 n = 0; n < 256; n++) {
        u32 c = n;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
u32 crc32_update(u32 crc, const u8 *p, size_t n)
{
    crc_init();
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
static u32 adler_update(u32 a, const u8 *p, size_t n)
{
    u32 s1 = a & 0xFFFF, s2 = a >> 16;
    while (n) {
        size_t k = n < 3800 ? n : 3800;
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521; s2 %= 65521;
    }
    return s2 << 16 | s1;
}

/* ---- bits ---------------------------------------------------------------------------- */
static int fill_byte(inflater *z)
{
    if (z->in_pos == z->in_len) {
        if (z->in_eof) return -1;
        int n = z->pull(z->ctx, z->in, (int)sizeof z->in);
        if (n <= 0) { z->in_eof = 1; if (n < 0) z->err = INFLATE_E_EOF; return -1; }
        z->in_pos = 0; z->in_len = n;
    }
    z->bitbuf |= (u64)z->in[z->in_pos++] << z->bitcnt;
    z->bitcnt += 8;
    return 0;
}
static int bits(inflater *z, int n, u32 *v)
{
    while (z->bitcnt < n) if (fill_byte(z)) return -1;
    *v = (u32)(z->bitbuf & ((1ull << n) - 1));
    z->bitbuf >>= n;
    z->bitcnt -= n;
    return 0;
}
static int byte_aligned(inflater *z, u8 *b)             /* whole bytes (after dropping partial bits) */
{
    u32 v;
    if (bits(z, 8, &v)) return -1;
    *b = (u8)v;
    return 0;
}

/* ---- Huffman ---------------------------------------------------------------------------- */
static int build(huff *h, const u8 *len, int n)
{
    u16 offs[MAXBITS + 1];
    for (int i = 0; i <= MAXBITS; i++) h->count[i] = 0;
    for (int s = 0; s < n; s++) h->count[len[s]]++;
    if (h->count[0] == n) return 0;              /* no codes: complete enough (a distance table may be empty) */
    int left = 1;
    for (int i = 1; i <= MAXBITS; i++) { left <<= 1; left -= h->count[i]; if (left < 0) return -1; }   /* over-subscribed */
    offs[1] = 0;
    for (int i = 1; i < MAXBITS; i++) offs[i + 1] = (u16)(offs[i] + h->count[i]);
    for (int s = 0; s < n; s++) if (len[s]) h->symbol[offs[len[s]]++] = (u16)s;
    return left;                                 /* > 0: incomplete (allowed only for single-code tables) */
}
static int decode(inflater *z, const huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        u32 b;
        if (bits(z, 1, &b)) return -2;
        code |= (int)b;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count; first += count;
        first <<= 1; code <<= 1;
    }
    return -1;
}

static const u16 LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8  LEXT[29]  = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                               4097, 6145, 8193, 12289, 16385, 24577 };
static const u8  DEXT[30]  = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int fixed_tables(inflater *z)
{
    u8 l[288];                                   /* all 288 count, though 286 and 287 never occur: they push the 9-bit codes up */
    int s = 0;
    for (; s < 144; s++) l[s] = 8;
    for (; s < 256; s++) l[s] = 9;
    for (; s < 280; s++) l[s] = 7;
    for (; s < 288; s++) l[s] = 8;
    build(&z->lit, l, 288);
    for (s = 0; s < 30; s++) l[s] = 5;
    build(&z->dist, l, 30);
    return 0;
}

static int dynamic_tables(inflater *z)
{
    static const u8 order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    u32 nlen, ndist, ncode, v;
    u8 lens[MAXLCODES + MAXDCODES];
    if (bits(z, 5, &nlen) || bits(z, 5, &ndist) || bits(z, 4, &ncode)) return INFLATE_E_EOF;
    nlen += 257; ndist += 1; ncode += 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) return INFLATE_E_DATA;
    u8 cl[19] = { 0 };
    for (u32 i = 0; i < ncode; i++) { if (bits(z, 3, &v)) return INFLATE_E_EOF; cl[order[i]] = (u8)v; }
    huff lencode;
    if (build(&lencode, cl, 19) != 0) return INFLATE_E_DATA;   /* must be complete */
    u32 i = 0;
    while (i < nlen + ndist) {
        int sym = decode(z, &lencode);
        if (sym < 0) return sym == -2 ? INFLATE_E_EOF : INFLATE_E_DATA;
        if (sym < 16) { lens[i++] = (u8)sym; continue; }
        u8 val = 0;
        u32 rep;
        if (sym == 16) { if (!i) return INFLATE_E_DATA; val = lens[i - 1]; if (bits(z, 2, &rep)) return INFLATE_E_EOF; rep += 3; }
        else if (sym == 17) { if (bits(z, 3, &rep)) return INFLATE_E_EOF; rep += 3; }
        else { if (bits(z, 7, &rep)) return INFLATE_E_EOF; rep += 11; }
        if (i + rep > nlen + ndist) return INFLATE_E_DATA;
        while (rep--) lens[i++] = val;
    }
    if (!lens[256]) return INFLATE_E_DATA;      /* no end-of-block code */
    int r = build(&z->lit, lens, (int)nlen);
    if (r < 0 || (r > 0 && nlen - z->lit.count[0] != 1)) return INFLATE_E_DATA;
    r = build(&z->dist, lens + nlen, (int)ndist);
    if (r < 0 || (r > 0 && ndist - z->dist.count[0] != 1)) return INFLATE_E_DATA;
    return 0;
}

/* ---- wrappers ---------------------------------------------------------------------------- */
static int wrap_header(inflater *z)
{
    u8 b;
    if (z->wrapper == ZW_GZIP) {
        u8 h[10];
        for (int i = 0; i < 10; i++) if (byte_aligned(z, &h[i])) return INFLATE_E_EOF;
        if (h[0] != 0x1F || h[1] != 0x8B || h[2] != 8 || (h[3] & 0xE0)) return INFLATE_E_DATA;
        if (h[3] & 4) {                              /* FEXTRA */
            u8 a, c;
            if (byte_aligned(z, &a) || byte_aligned(z, &c)) return INFLATE_E_EOF;
            for (u32 n = (u32)a | (u32)c << 8; n; n--) if (byte_aligned(z, &b)) return INFLATE_E_EOF;
        }
        for (int f = 8; f <= 16; f <<= 1)            /* FNAME, FCOMMENT: zero-terminated */
            if (h[3] & f) do { if (byte_aligned(z, &b)) return INFLATE_E_EOF; } while (b);
        if (h[3] & 2) { if (byte_aligned(z, &b) || byte_aligned(z, &b)) return INFLATE_E_EOF; }   /* FHCRC */
        return 0;
    }
    if (z->wrapper == ZW_ZLIB || z->wrapper == ZW_AUTO_DEFLATE) {
        /* peek two bytes: a zlib header has CM 8 and (CMF*256 + FLG) % 31 == 0 */
        while (z->bitcnt < 16) if (fill_byte(z)) return INFLATE_E_EOF;
        u8 cmf = (u8)z->bitbuf, flg = (u8)(z->bitbuf >> 8);
        int zlib = (cmf & 0x0F) == 8 && (cmf >> 4) <= 7 && ((u32)cmf * 256 + flg) % 31 == 0 && !(flg & 0x20);
        if (!zlib) {
            if (z->wrapper == ZW_ZLIB) return INFLATE_E_DATA;
            z->wrapper = ZW_RAW;                      /* servers that send raw deflate as "deflate" */
            return 0;
        }
        z->bitbuf >>= 16; z->bitcnt -= 16;
        z->wrapper = ZW_ZLIB;
    }
    return 0;
}

static int wrap_trailer(inflater *z)
{
    z->bitbuf >>= z->bitcnt & 7;                     /* to a byte boundary */
    z->bitcnt -= z->bitcnt & 7;
    u8 t[8];
    if (z->wrapper == ZW_GZIP) {
        for (int i = 0; i < 8; i++) if (byte_aligned(z, &t[i])) return INFLATE_E_EOF;
        if (ld32le(t) != z->crc || ld32le(t + 4) != (u32)z->total) return INFLATE_E_DATA;
    } else if (z->wrapper == ZW_ZLIB) {
        for (int i = 0; i < 4; i++) if (byte_aligned(z, &t[i])) return INFLATE_E_EOF;
        if (ld32be(t) != z->adler) return INFLATE_E_DATA;
    }
    return 0;
}

/* ---- the decoder -------------------------------------------------------------------------- */
inflater *inflate_new(int wrapper, inflate_pull_fn pull, void *ctx)
{
    inflater *z = tls_alloc(sizeof *z);
    if (!z) return NULL;
    memset(z, 0, sizeof *z);
    z->pull = pull; z->ctx = ctx; z->wrapper = wrapper;
    z->state = S_WRAP_HDR;
    z->adler = 1;
    return z;
}
void inflate_free(inflater *z) { tls_free(z); }

static inline void put(inflater *z, u8 c, u8 *out, int *n)
{
    z->win[z->wpos++ & (WSIZE - 1)] = c;
    out[(*n)++] = c;
}

int inflate_read(inflater *z, u8 *out, int max)
{
    int n = 0, r;
    while (n < max) {
        switch (z->state) {
        case S_WRAP_HDR:
            if ((r = wrap_header(z))) goto fail;
            z->state = S_BLOCK_HDR;
            break;
        case S_BLOCK_HDR: {
            u32 h;
            if (z->last) { z->state = S_TRAILER; break; }
            if (bits(z, 3, &h)) { r = INFLATE_E_EOF; goto fail; }
            z->last = h & 1;
            u32 type = h >> 1;
            if (type == 0) {
                z->bitbuf >>= z->bitcnt & 7; z->bitcnt -= z->bitcnt & 7;
                u32 len, nlen;
                if (bits(z, 16, &len) || bits(z, 16, &nlen)) { r = INFLATE_E_EOF; goto fail; }
                if ((len ^ 0xFFFF) != nlen) { r = INFLATE_E_DATA; goto fail; }
                z->stored_left = len;
                z->state = S_STORED;
            } else if (type == 1) { fixed_tables(z); z->state = S_CODES; }
            else if (type == 2) { if ((r = dynamic_tables(z))) goto fail; z->state = S_CODES; }
            else { r = INFLATE_E_DATA; goto fail; }
            break;
        }
        case S_STORED:
            while (z->stored_left && n < max) {
                u8 b;
                if (byte_aligned(z, &b)) { r = INFLATE_E_EOF; goto fail; }
                put(z, b, out, &n);
                z->stored_left--;
            }
            if (!z->stored_left) z->state = S_BLOCK_HDR;
            break;
        case S_CODES: {
            int sym = decode(z, &z->lit);
            if (sym < 0) { r = sym == -2 ? INFLATE_E_EOF : INFLATE_E_DATA; goto fail; }
            if (sym < 256) { put(z, (u8)sym, out, &n); break; }
            if (sym == 256) { z->state = S_BLOCK_HDR; break; }
            sym -= 257;
            if (sym >= 29) { r = INFLATE_E_DATA; goto fail; }
            u32 e, d;
            if (bits(z, LEXT[sym], &e)) { r = INFLATE_E_EOF; goto fail; }
            z->copy_len = LBASE[sym] + (int)e;
            int ds = decode(z, &z->dist);
            if (ds < 0 || ds >= 30) { r = ds == -2 ? INFLATE_E_EOF : INFLATE_E_DATA; goto fail; }
            if (bits(z, DEXT[ds], &d)) { r = INFLATE_E_EOF; goto fail; }
            z->copy_dist = DBASE[ds] + (int)d;
            if ((u64)z->copy_dist > z->total + (u64)n) { r = INFLATE_E_DATA; goto fail; }   /* before the start */
            z->state = S_COPY;
            break;
        }
        case S_COPY:
            while (z->copy_len && n < max) {
                put(z, z->win[(z->wpos - (u32)z->copy_dist) & (WSIZE - 1)], out, &n);
                z->copy_len--;
            }
            if (!z->copy_len) z->state = S_CODES;
            break;
        case S_TRAILER:
            /* checksums cover everything handed out so far */
            z->crc = crc32_update(z->crc, out, (size_t)n);
            z->adler = adler_update(z->adler, out, (size_t)n);
            z->total += (u64)n;
            if ((r = wrap_trailer(z))) { z->state = S_ERROR; z->err = r; return r; }
            z->state = S_DONE;
            return n;
        case S_DONE:
            goto out;
        case S_ERROR:
            return z->err;
        }
    }
out:
    if (z->state != S_DONE) {
        z->crc = crc32_update(z->crc, out, (size_t)n);
        z->adler = adler_update(z->adler, out, (size_t)n);
        z->total += (u64)n;
    }
    return n;
fail:
    if (z->err == INFLATE_E_EOF && r == INFLATE_E_DATA) r = INFLATE_E_EOF;
    z->state = S_ERROR;
    z->err = r;
    return r;
}
