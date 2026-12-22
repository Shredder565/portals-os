/*
 * hash.c - SHA-1, SHA-256, SHA-384, SHA-512 (FIPS 180-4), HMAC (RFC 2104),
 * HKDF (RFC 5869), HKDF-Expand-Label (RFC 8446 7.1), the TLS 1.2 PRF
 * (RFC 5246 5) and PBKDF2 (RFC 8018). No secret-dependent branches.
 */
#include "crypto.h"

int tls_cpu_override = -1;

static inline u32 ror32(u32 x, int n) { return (x >> n) | (x << (32 - n)); }
static inline u64 ror64(u64 x, int n) { return (x >> n) | (x << (64 - n)); }
static inline u32 rol32(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

/* ---- SHA-1 (only for certificate thumbprints, old signatures, bcrypt) ----- */
static void sha1_block(u32 h[5], const u8 *p)
{
    u32 w[80];
    for (int i = 0; i < 16; i++) w[i] = ld32be(p + 4 * i);
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        u32 t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

void sha1_init(hash_state *s)
{
    static const u32 iv[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    memcpy(s->s1.h, iv, sizeof iv);
    s->s1.len = 0;
}

void sha1_update(hash_state *s, const void *data, size_t n)
{
    sha1_ctx *c = &s->s1;
    const u8 *p = data;
    size_t used = (size_t)(c->len & 63);
    c->len += n;
    if (used) {
        size_t k = 64 - used < n ? 64 - used : n;
        memcpy(c->buf + used, p, k);
        p += k; n -= k; used += k;
        if (used < 64) return;
        sha1_block(c->h, c->buf);
    }
    for (; n >= 64; p += 64, n -= 64) sha1_block(c->h, p);
    if (n) memcpy(c->buf, p, n);
}

void sha1_final(hash_state *s, u8 out[20])
{
    sha1_ctx *c = &s->s1;
    u64 bits = c->len * 8;
    size_t used = (size_t)(c->len & 63);
    c->buf[used++] = 0x80;
    if (used > 56) { memset(c->buf + used, 0, 64 - used); sha1_block(c->h, c->buf); used = 0; }
    memset(c->buf + used, 0, 56 - used);
    st64be(c->buf + 56, bits);
    sha1_block(c->h, c->buf);
    for (int i = 0; i < 5; i++) st32be(out + 4 * i, c->h[i]);
}

/* ---- SHA-256 ------------------------------------------------------------- */
static const u32 K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

static void sha256_block(u32 h[8], const u8 *p)
{
    u32 w[64];
    for (int i = 0; i < 16; i++) w[i] = ld32be(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        u32 s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        u32 t1 = hh + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        u32 t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha256_init(hash_state *s)
{
    static const u32 iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->s256.h, iv, sizeof iv);
    s->s256.len = 0;
}

void sha256_update(hash_state *s, const void *data, size_t n)
{
    sha256_ctx *c = &s->s256;
    const u8 *p = data;
    size_t used = (size_t)(c->len & 63);
    c->len += n;
    if (used) {
        size_t k = 64 - used < n ? 64 - used : n;
        memcpy(c->buf + used, p, k);
        p += k; n -= k; used += k;
        if (used < 64) return;
        sha256_block(c->h, c->buf);
    }
    for (; n >= 64; p += 64, n -= 64) sha256_block(c->h, p);
    if (n) memcpy(c->buf, p, n);
}

void sha256_final(hash_state *s, u8 out[32])
{
    sha256_ctx *c = &s->s256;
    u64 bits = c->len * 8;
    size_t used = (size_t)(c->len & 63);
    c->buf[used++] = 0x80;
    if (used > 56) { memset(c->buf + used, 0, 64 - used); sha256_block(c->h, c->buf); used = 0; }
    memset(c->buf + used, 0, 56 - used);
    st64be(c->buf + 56, bits);
    sha256_block(c->h, c->buf);
    for (int i = 0; i < 8; i++) st32be(out + 4 * i, c->h[i]);
}

/* ---- SHA-512 / SHA-384 ------------------------------------------------------ */
static const u64 K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull,
    0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull, 0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull, 0x983e5152ee66dfabull,
    0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull,
    0x53380d139d95b3dfull, 0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull, 0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull,
    0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull,
    0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull, 0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull };

static void sha512_block(u64 h[8], const u8 *p)
{
    u64 w[80];
    for (int i = 0; i < 16; i++) w[i] = ld64be(p + 8 * i);
    for (int i = 16; i < 80; i++) {
        u64 s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        u64 s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u64 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; i++) {
        u64 t1 = hh + (ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i];
        u64 t2 = (ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha512_init(hash_state *s)
{
    static const u64 iv[8] = { 0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                               0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull };
    memcpy(s->s512.h, iv, sizeof iv);
    s->s512.len = 0;
}

void sha384_init(hash_state *s)
{
    static const u64 iv[8] = { 0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull, 0x9159015a3070dd17ull, 0x152fecd8f70e5939ull,
                               0x67332667ffc00b31ull, 0x8eb44a8768581511ull, 0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull };
    memcpy(s->s512.h, iv, sizeof iv);
    s->s512.len = 0;
}

void sha512_update(hash_state *s, const void *data, size_t n)
{
    sha512_ctx *c = &s->s512;
    const u8 *p = data;
    size_t used = (size_t)(c->len & 127);
    c->len += n;
    if (used) {
        size_t k = 128 - used < n ? 128 - used : n;
        memcpy(c->buf + used, p, k);
        p += k; n -= k; used += k;
        if (used < 128) return;
        sha512_block(c->h, c->buf);
    }
    for (; n >= 128; p += 128, n -= 128) sha512_block(c->h, p);
    if (n) memcpy(c->buf, p, n);
}

static void sha512_finish(sha512_ctx *c, u8 *out, int words)
{
    u64 bits = c->len * 8;
    size_t used = (size_t)(c->len & 127);
    c->buf[used++] = 0x80;
    if (used > 112) { memset(c->buf + used, 0, 128 - used); sha512_block(c->h, c->buf); used = 0; }
    memset(c->buf + used, 0, 120 - used);
    st64be(c->buf + 120, bits);                    /* lengths below 2^64 bits */
    sha512_block(c->h, c->buf);
    for (int i = 0; i < words; i++) st64be(out + 8 * i, c->h[i]);
}
void sha512_final(hash_state *s, u8 out[64]) { sha512_finish(&s->s512, out, 8); }
void sha384_final(hash_state *s, u8 out[48]) { sha512_finish(&s->s512, out, 6); }

/* ---- the generic interface -------------------------------------------------- */
static const hash_desc hashes[HASH_COUNT] = {
    [HASH_SHA1]   = { HASH_SHA1, "SHA1", 20, 64, sha1_init, sha1_update, sha1_final },
    [HASH_SHA256] = { HASH_SHA256, "SHA256", 32, 64, sha256_init, sha256_update, sha256_final },
    [HASH_SHA384] = { HASH_SHA384, "SHA384", 48, 128, sha384_init, sha512_update, sha384_final },
    [HASH_SHA512] = { HASH_SHA512, "SHA512", 64, 128, sha512_init, sha512_update, sha512_final },
};

const hash_desc *hash_get(int id) { return id > HASH_NONE && id < HASH_COUNT ? &hashes[id] : NULL; }
void hash_init(hash_ctx *c, const hash_desc *h) { c->h = h; h->init(&c->s); }
void hash_update(hash_ctx *c, const void *data, size_t len) { c->h->update(&c->s, data, len); }
void hash_final(hash_ctx *c, u8 *out) { c->h->final(&c->s, out); tls_wipe(&c->s, sizeof c->s); }
void hash_peek(const hash_ctx *c, u8 *out) { hash_state t = c->s; c->h->final(&t, out); tls_wipe(&t, sizeof t); }
void hash_once(const hash_desc *h, const void *data, size_t len, u8 *out)
{
    hash_state s;
    h->init(&s); h->update(&s, data, len); h->final(&s, out);
    tls_wipe(&s, sizeof s);
}

/* ---- HMAC ---------------------------------------------------------------------- */
void hmac_init(hmac_ctx *c, const hash_desc *h, const void *key, size_t klen)
{
    u8 k[HASH_BLOCK_MAX], pad[HASH_BLOCK_MAX];
    memset(k, 0, sizeof k);
    if (klen > h->block) hash_once(h, key, klen, k);
    else if (klen) memcpy(k, key, klen);
    c->h = h;
    for (u32 i = 0; i < h->block; i++) pad[i] = k[i] ^ 0x36;
    h->init(&c->in); h->update(&c->in, pad, h->block);
    for (u32 i = 0; i < h->block; i++) pad[i] = k[i] ^ 0x5C;
    h->init(&c->out); h->update(&c->out, pad, h->block);
    tls_wipe(k, sizeof k); tls_wipe(pad, sizeof pad);
}
void hmac_update(hmac_ctx *c, const void *data, size_t len) { c->h->update(&c->in, data, len); }
void hmac_final(hmac_ctx *c, u8 *out)
{
    u8 d[HASH_MAX];
    c->h->final(&c->in, d);
    c->h->update(&c->out, d, c->h->size);
    c->h->final(&c->out, out);
    tls_wipe(d, sizeof d);
    tls_wipe(&c->in, sizeof c->in); tls_wipe(&c->out, sizeof c->out);
}
void hmac(const hash_desc *h, const void *key, size_t klen, const void *data, size_t len, u8 *out)
{
    hmac_ctx c;
    hmac_init(&c, h, key, klen);
    hmac_update(&c, data, len);
    hmac_final(&c, out);
}

/* ---- HKDF ------------------------------------------------------------------------ */
void hkdf_extract(const hash_desc *h, const void *salt, size_t slen, const void *ikm, size_t ilen, u8 *prk)
{
    u8 zero[HASH_MAX];
    if (!salt) { memset(zero, 0, sizeof zero); salt = zero; slen = h->size; }
    hmac(h, salt, slen, ikm, ilen, prk);
}

int hkdf_expand(const hash_desc *h, const u8 *prk, const void *info, size_t ilen, u8 *out, size_t olen)
{
    u8 t[HASH_MAX];
    size_t tlen = 0, done = 0;
    if (olen > 255 * h->size) return -1;
    for (u8 i = 1; done < olen; i++) {
        hmac_ctx c;
        hmac_init(&c, h, prk, h->size);
        hmac_update(&c, t, tlen);
        hmac_update(&c, info, ilen);
        hmac_update(&c, &i, 1);
        hmac_final(&c, t);
        tlen = h->size;
        size_t k = olen - done < tlen ? olen - done : tlen;
        memcpy(out + done, t, k);
        done += k;
    }
    tls_wipe(t, sizeof t);
    return 0;
}

void hkdf_expand_label(const hash_desc *h, const u8 *secret, const char *label,
                       const void *ctx, size_t clen, u8 *out, size_t olen)
{
    u8 info[2 + 1 + 6 + 64 + 1 + HASH_MAX];
    size_t ll = strlen(label), n = 0;
    info[n++] = (u8)(olen >> 8); info[n++] = (u8)olen;
    info[n++] = (u8)(6 + ll);
    memcpy(info + n, "tls13 ", 6); n += 6;
    memcpy(info + n, label, ll); n += ll;
    info[n++] = (u8)clen;
    if (clen) memcpy(info + n, ctx, clen);
    n += clen;
    hkdf_expand(h, secret, info, n, out, olen);
}

/* P_hash (RFC 5246 5): A(i) = HMAC(secret, A(i-1)), output HMAC(secret, A(i) + seed) */
void tls12_prf(const hash_desc *h, const void *secret, size_t slen, const char *label,
               const void *seed, size_t seedlen, u8 *out, size_t olen)
{
    u8 a[HASH_MAX], t[HASH_MAX];
    size_t ll = strlen(label), done = 0;
    hmac_ctx c;
    hmac_init(&c, h, secret, slen);                 /* A(1) */
    hmac_update(&c, label, ll);
    hmac_update(&c, seed, seedlen);
    hmac_final(&c, a);
    while (done < olen) {
        hmac_init(&c, h, secret, slen);
        hmac_update(&c, a, h->size);
        hmac_update(&c, label, ll);
        hmac_update(&c, seed, seedlen);
        hmac_final(&c, t);
        size_t k = olen - done < h->size ? olen - done : h->size;
        memcpy(out + done, t, k);
        done += k;
        hmac(h, secret, slen, a, h->size, a);
    }
    tls_wipe(a, sizeof a); tls_wipe(t, sizeof t);
}

int pbkdf2(const hash_desc *h, const void *pw, size_t pwlen, const void *salt, size_t slen,
           u32 iterations, u8 *out, size_t olen)
{
    u8 u[HASH_MAX], t[HASH_MAX], ctr[4];
    hmac_ctx base, c;
    if (!iterations) return -1;
    hmac_init(&base, h, pw, pwlen);
    for (u32 blk = 1, done = 0; done < olen; blk++) {
        st32be(ctr, blk);
        c = base;
        hmac_update(&c, salt, slen);
        hmac_update(&c, ctr, 4);
        hmac_final(&c, u);
        memcpy(t, u, h->size);
        for (u32 i = 1; i < iterations; i++) {
            c = base;
            hmac_update(&c, u, h->size);
            hmac_final(&c, u);
            for (u32 k = 0; k < h->size; k++) t[k] ^= u[k];
        }
        size_t k = olen - done < h->size ? olen - done : h->size;
        memcpy(out + done, t, k);
        done += (u32)k;
    }
    tls_wipe(u, sizeof u); tls_wipe(t, sizeof t); tls_wipe(&base, sizeof base);
    return 0;
}

/* MGF1 (RFC 8017 B.2.1): out ^= MGF1(seed, olen) */
void mgf1_xor(const hash_desc *h, const u8 *seed, size_t slen, u8 *out, size_t olen)
{
    u8 d[HASH_MAX], ctr[4];
    for (u32 i = 0, done = 0; done < olen; i++) {
        hash_state s;
        st32be(ctr, i);
        h->init(&s); h->update(&s, seed, slen); h->update(&s, ctr, 4); h->final(&s, d);
        for (u32 k = 0; k < h->size && done < olen; k++) out[done++] ^= d[k];
    }
}
