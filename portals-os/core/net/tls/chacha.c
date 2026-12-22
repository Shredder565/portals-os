/*
 * chacha.c - ChaCha20, Poly1305 and the ChaCha20-Poly1305 AEAD (RFC 8439).
 * Poly1305 with 26-bit limbs (32x32 -> 64 multiplications), constant time.
 */
#include "crypto.h"

static inline u32 rotl(u32 v, int n) { return (v << n) | (v >> (32 - n)); }
#define QR(a, b, c, d) a += b; d ^= a; d = rotl(d, 16); c += d; b ^= c; b = rotl(b, 12); \
                       a += b; d ^= a; d = rotl(d, 8);  c += d; b ^= c; b = rotl(b, 7)

static void chacha_block(const u32 in[16], u8 out[64])
{
    u32 x[16];
    memcpy(x, in, sizeof x);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]); QR(x[1], x[5], x[9], x[13]); QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]); QR(x[2], x[7], x[8], x[13]); QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) st32le(out + 4 * i, x[i] + in[i]);
}

void chacha20_xor(const u8 key[32], const u8 nonce[12], u32 counter, const u8 *in, u8 *out, size_t len)
{
    u32 st[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };
    u8 ks[64];
    for (int i = 0; i < 8; i++) st[4 + i] = ld32le(key + 4 * i);
    st[12] = counter;
    for (int i = 0; i < 3; i++) st[13 + i] = ld32le(nonce + 4 * i);
    while (len) {
        chacha_block(st, ks);
        st[12]++;
        size_t n = len < 64 ? len : 64;
        for (size_t i = 0; i < n; i++) out[i] = in[i] ^ ks[i];
        in += n; out += n; len -= n;
    }
    tls_wipe(ks, sizeof ks); tls_wipe(st, sizeof st);
}

/* ---- Poly1305 ---------------------------------------------------------------- */
void poly1305_init(poly1305_ctx *c, const u8 key[32])
{
    c->r[0] = ld32le(key) & 0x3ffffff;
    c->r[1] = (ld32le(key + 3) >> 2) & 0x3ffff03;
    c->r[2] = (ld32le(key + 6) >> 4) & 0x3ffc0ff;
    c->r[3] = (ld32le(key + 9) >> 6) & 0x3f03fff;
    c->r[4] = (ld32le(key + 12) >> 8) & 0x00fffff;
    for (int i = 0; i < 5; i++) c->h[i] = 0;
    for (int i = 0; i < 4; i++) c->pad[i] = ld32le(key + 16 + 4 * i);
    c->n = 0;
}

static void poly_blocks(poly1305_ctx *c, const u8 *m, size_t len, u32 hibit)
{
    u32 r0 = c->r[0], r1 = c->r[1], r2 = c->r[2], r3 = c->r[3], r4 = c->r[4];
    u32 s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    u32 h0 = c->h[0], h1 = c->h[1], h2 = c->h[2], h3 = c->h[3], h4 = c->h[4];
    while (len >= 16) {
        h0 += ld32le(m) & 0x3ffffff;
        h1 += (ld32le(m + 3) >> 2) & 0x3ffffff;
        h2 += (ld32le(m + 6) >> 4) & 0x3ffffff;
        h3 += (ld32le(m + 9) >> 6) & 0x3ffffff;
        h4 += (ld32le(m + 12) >> 8) | hibit;
        u64 d0 = (u64)h0 * r0 + (u64)h1 * s4 + (u64)h2 * s3 + (u64)h3 * s2 + (u64)h4 * s1;
        u64 d1 = (u64)h0 * r1 + (u64)h1 * r0 + (u64)h2 * s4 + (u64)h3 * s3 + (u64)h4 * s2;
        u64 d2 = (u64)h0 * r2 + (u64)h1 * r1 + (u64)h2 * r0 + (u64)h3 * s4 + (u64)h4 * s3;
        u64 d3 = (u64)h0 * r3 + (u64)h1 * r2 + (u64)h2 * r1 + (u64)h3 * r0 + (u64)h4 * s4;
        u64 d4 = (u64)h0 * r4 + (u64)h1 * r3 + (u64)h2 * r2 + (u64)h3 * r1 + (u64)h4 * r0;
        u32 cr;
        cr = (u32)(d0 >> 26); h0 = (u32)d0 & 0x3ffffff; d1 += cr;
        cr = (u32)(d1 >> 26); h1 = (u32)d1 & 0x3ffffff; d2 += cr;
        cr = (u32)(d2 >> 26); h2 = (u32)d2 & 0x3ffffff; d3 += cr;
        cr = (u32)(d3 >> 26); h3 = (u32)d3 & 0x3ffffff; d4 += cr;
        cr = (u32)(d4 >> 26); h4 = (u32)d4 & 0x3ffffff; h0 += cr * 5;
        cr = h0 >> 26; h0 &= 0x3ffffff; h1 += cr;
        m += 16; len -= 16;
    }
    c->h[0] = h0; c->h[1] = h1; c->h[2] = h2; c->h[3] = h3; c->h[4] = h4;
}

void poly1305_update(poly1305_ctx *c, const u8 *m, size_t len)
{
    if (c->n) {
        size_t k = 16 - c->n < len ? 16 - c->n : len;
        memcpy(c->buf + c->n, m, k);
        c->n += k; m += k; len -= k;
        if (c->n < 16) return;
        poly_blocks(c, c->buf, 16, 1u << 24);
        c->n = 0;
    }
    size_t whole = len & ~(size_t)15;
    if (whole) poly_blocks(c, m, whole, 1u << 24);
    m += whole; len -= whole;
    if (len) { memcpy(c->buf, m, len); c->n = len; }
}

void poly1305_final(poly1305_ctx *c, u8 tag[16])
{
    if (c->n) {
        c->buf[c->n] = 1;
        for (size_t i = c->n + 1; i < 16; i++) c->buf[i] = 0;
        poly_blocks(c, c->buf, 16, 0);
    }
    u32 h0 = c->h[0], h1 = c->h[1], h2 = c->h[2], h3 = c->h[3], h4 = c->h[4], cr;
    cr = h1 >> 26; h1 &= 0x3ffffff; h2 += cr;
    cr = h2 >> 26; h2 &= 0x3ffffff; h3 += cr;
    cr = h3 >> 26; h3 &= 0x3ffffff; h4 += cr;
    cr = h4 >> 26; h4 &= 0x3ffffff; h0 += cr * 5;
    cr = h0 >> 26; h0 &= 0x3ffffff; h1 += cr;
    /* g = h + 5 - 2^130; take g if it did not go negative */
    u32 g0 = h0 + 5; cr = g0 >> 26; g0 &= 0x3ffffff;
    u32 g1 = h1 + cr; cr = g1 >> 26; g1 &= 0x3ffffff;
    u32 g2 = h2 + cr; cr = g2 >> 26; g2 &= 0x3ffffff;
    u32 g3 = h3 + cr; cr = g3 >> 26; g3 &= 0x3ffffff;
    u32 g4 = h4 + cr - (1u << 26);
    u32 mask = (g4 >> 31) - 1;                       /* all ones if g4 >= 0 */
    h0 = (h0 & ~mask) | (g0 & mask); h1 = (h1 & ~mask) | (g1 & mask);
    h2 = (h2 & ~mask) | (g2 & mask); h3 = (h3 & ~mask) | (g3 & mask);
    h4 = (h4 & ~mask) | (g4 & mask);
    u64 f;
    u32 w0 = h0 | (h1 << 26), w1 = (h1 >> 6) | (h2 << 20), w2 = (h2 >> 12) | (h3 << 14), w3 = (h3 >> 18) | (h4 << 8);
    f = (u64)w0 + c->pad[0];             st32le(tag, (u32)f);
    f = (u64)w1 + c->pad[1] + (f >> 32); st32le(tag + 4, (u32)f);
    f = (u64)w2 + c->pad[2] + (f >> 32); st32le(tag + 8, (u32)f);
    f = (u64)w3 + c->pad[3] + (f >> 32); st32le(tag + 12, (u32)f);
    tls_wipe(c, sizeof *c);
}

/* ---- AEAD ------------------------------------------------------------------------ */
static void aead_mac(const u8 key[32], const u8 nonce[12], const u8 *aad, size_t alen,
                     const u8 *ct, size_t len, u8 tag[16])
{
    u8 otk[64], zero[64] = { 0 }, lens[16];
    chacha20_xor(key, nonce, 0, zero, otk, 64);
    poly1305_ctx p;
    poly1305_init(&p, otk);
    poly1305_update(&p, aad, alen);
    if (alen & 15) poly1305_update(&p, zero, 16 - (alen & 15));
    poly1305_update(&p, ct, len);
    if (len & 15) poly1305_update(&p, zero, 16 - (len & 15));
    st64le(lens, alen); st64le(lens + 8, len);
    poly1305_update(&p, lens, 16);
    poly1305_final(&p, tag);
    tls_wipe(otk, sizeof otk);
}

void chacha20poly1305_seal(const u8 key[32], const u8 nonce[12], const u8 *aad, size_t alen,
                           const u8 *in, size_t len, u8 *out, u8 tag[16])
{
    chacha20_xor(key, nonce, 1, in, out, len);
    aead_mac(key, nonce, aad, alen, out, len, tag);
}

int chacha20poly1305_open(const u8 key[32], const u8 nonce[12], const u8 *aad, size_t alen,
                          const u8 *in, size_t len, u8 *out, const u8 tag[16])
{
    u8 t[16];
    aead_mac(key, nonce, aad, alen, in, len, t);
    if (!ct_memeq(t, tag, 16)) return -1;
    chacha20_xor(key, nonce, 1, in, out, len);
    return 0;
}
