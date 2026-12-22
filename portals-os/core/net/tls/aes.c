/*
 * aes.c - AES (FIPS 197) and GCM (NIST SP 800-38D) without lookup tables.
 *
 * Portable path: the state is two 64-bit words (8 bytes each). SubBytes is
 * computed, not looked up: x^254 in GF(2^8) (the multiplicative inverse,
 * 0 -> 0) with branch-free byte-parallel ("SWAR") multiplications, then the
 * affine map. So no memory access depends on key or data (no cache-timing
 * leak), at the price of speed (a few MB/s). With AES-NI (CPUID) encryption
 * uses AESENC/AESENCLAST on the same round keys.
 * GHASH: branch-free 64x64 carry-less multiplications (masked shifts), or
 * PCLMULQDQ; then the same reduction.
 */
#include "crypto.h"

/* ---- GF(2^8) arithmetic on 8 bytes at once ---------------------------------- */
#define L01 0x0101010101010101ull
static inline u64 xtime8(u64 a) { return ((a << 1) & 0xFEFEFEFEFEFEFEFEull) ^ (((a >> 7) & L01) * 0x1B); }
static u64 gmul8(u64 a, u64 b)
{
    u64 r = 0;
    for (int i = 0; i < 8; i++) {
        r ^= a & (((b >> i) & L01) * 0xFF);
        a = xtime8(a);
    }
    return r;
}
static u64 ginv8(u64 x)                         /* x^254 lane by lane */
{
    u64 x2 = gmul8(x, x), x3 = gmul8(x2, x), x6 = gmul8(x3, x3), x12 = gmul8(x6, x6);
    u64 x15 = gmul8(x12, x3), x30 = gmul8(x15, x15), x60 = gmul8(x30, x30), x120 = gmul8(x60, x60);
    u64 x240 = gmul8(x120, x120), x252 = gmul8(x240, x12);
    return gmul8(x252, x2);
}
static inline u64 rotl8(u64 x, int k)            /* rotate every byte left by k (1..7) */
{
    u64 hi = (u64)(0xFFu << k & 0xFF) * L01, lo = (u64)(0xFFu >> (8 - k)) * L01;
    return ((x << k) & hi) | ((x >> (8 - k)) & lo);
}
static inline u64 sbox8(u64 x)
{
    u64 b = ginv8(x);
    return b ^ rotl8(b, 1) ^ rotl8(b, 2) ^ rotl8(b, 3) ^ rotl8(b, 4) ^ (0x63 * L01);
}
static inline u64 inv_sbox8(u64 x)
{
    u64 b = rotl8(x, 1) ^ rotl8(x, 3) ^ rotl8(x, 6) ^ (0x05 * L01);
    return ginv8(b);
}
static u32 subword(u32 w) { return (u32)sbox8(w); }

/* ---- key schedule ------------------------------------------------------------------ */
int aes_setkey(aes_key *k, const u8 *key, size_t len)
{
    int nk = (int)len / 4;
    if (len != 16 && len != 24 && len != 32) return -1;
    k->rounds = nk + 6;
    int total = 4 * (k->rounds + 1);
    for (int i = 0; i < nk; i++) k->rk[i] = ld32be(key + 4 * i);
    u32 rcon = 1;
    for (int i = nk; i < total; i++) {
        u32 t = k->rk[i - 1];
        if (i % nk == 0) {
            t = subword((t << 8) | (t >> 24)) ^ (rcon << 24);
            rcon = (rcon << 1) ^ (0x11B & (0u - (rcon >> 7)));
        } else if (nk > 6 && i % nk == 4) t = subword(t);
        k->rk[i] = k->rk[i - nk] ^ t;
    }
    for (int i = 0; i < total; i++) st32be(k->rkb + 4 * i, k->rk[i]);
    return 0;
}

/* ---- portable rounds: state as bytes s[r + 4c] ------------------------------------------ */
static inline void sub_bytes(u8 s[16], int inv)
{
    u64 a = ld64le(s), b = ld64le(s + 8);
    if (inv) { a = inv_sbox8(a); b = inv_sbox8(b); }
    else { a = sbox8(a); b = sbox8(b); }
    st64le(s, a); st64le(s + 8, b);
}
static inline void shift_rows(u8 s[16])
{
    u8 t[16];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) t[r + 4 * c] = s[r + 4 * ((c + r) & 3)];
    memcpy(s, t, 16);
}
static inline void inv_shift_rows(u8 s[16])
{
    u8 t[16];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) t[r + 4 * ((c + r) & 3)] = s[r + 4 * c];
    memcpy(s, t, 16);
}
static inline u8 xt(u8 a) { return (u8)((a << 1) ^ (0x1B & (0u - (a >> 7)))); }
static inline void mix_columns(u8 s[16])
{
    for (int c = 0; c < 4; c++) {
        u8 *p = s + 4 * c, a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3], all = a0 ^ a1 ^ a2 ^ a3;
        p[0] ^= all ^ xt(a0 ^ a1); p[1] ^= all ^ xt(a1 ^ a2);
        p[2] ^= all ^ xt(a2 ^ a3); p[3] ^= all ^ xt(a3 ^ a0);
    }
}
static inline void inv_mix_columns(u8 s[16])
{
    for (int c = 0; c < 4; c++) {                 /* premultiply by (04 x^2 + 05) then MixColumns */
        u8 *p = s + 4 * c;
        u8 u = xt(xt(p[0] ^ p[2])), v = xt(xt(p[1] ^ p[3]));
        p[0] ^= u; p[1] ^= v; p[2] ^= u; p[3] ^= v;
    }
    mix_columns(s);
}
static inline void add_rk(u8 s[16], const u8 *rk) { for (int i = 0; i < 16; i++) s[i] ^= rk[i]; }

static void aes_encrypt_soft(const aes_key *k, const u8 in[16], u8 out[16])
{
    u8 s[16];
    memcpy(s, in, 16);
    add_rk(s, k->rkb);
    for (int r = 1; r < k->rounds; r++) {
        sub_bytes(s, 0); shift_rows(s); mix_columns(s); add_rk(s, k->rkb + 16 * r);
    }
    sub_bytes(s, 0); shift_rows(s); add_rk(s, k->rkb + 16 * k->rounds);
    memcpy(out, s, 16);
}

void aes_decrypt(const aes_key *k, const u8 in[16], u8 out[16])
{
    u8 s[16];
    memcpy(s, in, 16);
    add_rk(s, k->rkb + 16 * k->rounds);
    for (int r = k->rounds - 1; r > 0; r--) {
        inv_shift_rows(s); sub_bytes(s, 1); add_rk(s, k->rkb + 16 * r); inv_mix_columns(s);
    }
    inv_shift_rows(s); sub_bytes(s, 1); add_rk(s, k->rkb);
    memcpy(out, s, 16);
}

/* ---- AES-NI ------------------------------------------------------------------------------- */
typedef long long v2di __attribute__((vector_size(16)));
static inline v2di load128(const u8 *p) { v2di v; memcpy(&v, p, 16); return v; }
static inline void store128(u8 *p, v2di v) { memcpy(p, &v, 16); }

__attribute__((target("aes,sse2")))
static void aes_encrypt_ni(const aes_key *k, const u8 in[16], u8 out[16])
{
    v2di s = load128(in) ^ load128(k->rkb);
    for (int r = 1; r < k->rounds; r++) s = __builtin_ia32_aesenc128(s, load128(k->rkb + 16 * r));
    s = __builtin_ia32_aesenclast128(s, load128(k->rkb + 16 * k->rounds));
    store128(out, s);
}

__attribute__((target("aes,sse2")))
static void aes_ctr_ni(const aes_key *k, u8 ctr[16], const u8 *in, u8 *out, size_t len)
{
    v2di rk[15];
    for (int r = 0; r <= k->rounds; r++) rk[r] = load128(k->rkb + 16 * r);
    u32 c = ld32be(ctr + 12);
    while (len) {
        u8 blk[4][16];
        int nb = len >= 64 ? 4 : (int)((len + 15) / 16);
        v2di s[4];
        for (int i = 0; i < nb; i++) { memcpy(blk[i], ctr, 12); st32be(blk[i] + 12, c++); s[i] = load128(blk[i]) ^ rk[0]; }
        for (int r = 1; r < k->rounds; r++) for (int i = 0; i < nb; i++) s[i] = __builtin_ia32_aesenc128(s[i], rk[r]);
        for (int i = 0; i < nb; i++) {
            s[i] = __builtin_ia32_aesenclast128(s[i], rk[k->rounds]);
            store128(blk[i], s[i]);
            size_t n = len < 16 ? len : 16;
            for (size_t j = 0; j < n; j++) out[j] = in[j] ^ blk[i][j];
            in += n; out += n; len -= n;
        }
    }
    st32be(ctr + 12, c);
}

void aes_encrypt(const aes_key *k, const u8 in[16], u8 out[16])
{
    if (tls_have_aesni()) aes_encrypt_ni(k, in, out);
    else aes_encrypt_soft(k, in, out);
}

void aes_ctr32(const aes_key *k, u8 ctr[16], const u8 *in, u8 *out, size_t len)
{
    if (tls_have_aesni()) { aes_ctr_ni(k, ctr, in, out, len); return; }
    u8 ks[16];
    u32 c = ld32be(ctr + 12);
    while (len) {
        st32be(ctr + 12, c++);
        aes_encrypt_soft(k, ctr, ks);
        size_t n = len < 16 ? len : 16;
        for (size_t j = 0; j < n; j++) out[j] = in[j] ^ ks[j];
        in += n; out += n; len -= n;
    }
    st32be(ctr + 12, c);
    tls_wipe(ks, sizeof ks);
}

/* ---- GHASH --------------------------------------------------------------------------------
 * Blocks are loaded big-endian into (hi, lo). The product of two such
 * "bit-reflected" values is a plain carry-less product shifted left by one,
 * then reduced modulo x^128 + x^7 + x^2 + x + 1 (reflected). */
static inline void clmul64_soft(u64 a, u64 b, u64 *hi, u64 *lo)
{
    u64 h = 0, l = 0;
    for (int i = 0; i < 64; i++) {
        u64 m = ct_mask64(b >> i);
        l ^= (a << i) & m;
        h ^= (i ? a >> (64 - i) : 0) & m;
    }
    *hi = h; *lo = l;
}

__attribute__((target("pclmul,sse2")))
static inline void clmul64_ni(u64 a, u64 b, u64 *hi, u64 *lo)
{
    v2di x = { (long long)a, 0 }, y = { (long long)b, 0 };
    v2di r = __builtin_ia32_pclmulqdq128(x, y, 0x00);
    *lo = (u64)r[0]; *hi = (u64)r[1];
}

static void gf128_mul(u64 *yh, u64 *yl, u64 hh, u64 hl)
{
    u64 a1, a0, b1, b0, c1, c0, d1, d0;
    if (tls_have_aesni()) {
        clmul64_ni(*yh, hh, &a1, &a0);      /* high x high */
        clmul64_ni(*yl, hl, &b1, &b0);      /* low x low */
        clmul64_ni(*yh, hl, &c1, &c0);
        clmul64_ni(*yl, hh, &d1, &d0);
    } else {
        clmul64_soft(*yh, hh, &a1, &a0);
        clmul64_soft(*yl, hl, &b1, &b0);
        clmul64_soft(*yh, hl, &c1, &c0);
        clmul64_soft(*yl, hh, &d1, &d0);
    }
    u64 x0 = a1, x1 = a0 ^ c1 ^ d1, x2 = b1 ^ c0 ^ d0, x3 = b0;   /* x0 most significant */
    x0 = (x0 << 1) | (x1 >> 63); x1 = (x1 << 1) | (x2 >> 63);      /* shift the 256-bit value left by 1 */
    x2 = (x2 << 1) | (x3 >> 63); x3 <<= 1;
    x1 ^= x3 ^ (x3 >> 1) ^ (x3 >> 2) ^ (x3 >> 7);
    x2 ^= (x3 << 63) ^ (x3 << 62) ^ (x3 << 57);
    x0 ^= x2 ^ (x2 >> 1) ^ (x2 >> 2) ^ (x2 >> 7);
    x1 ^= (x2 << 63) ^ (x2 << 62) ^ (x2 << 57);
    *yh = x0; *yl = x1;
}

static void ghash_blocks(const gcm_key *g, u64 *yh, u64 *yl, const u8 *p, size_t len)
{
    while (len) {
        u8 b[16] = { 0 };
        size_t n = len < 16 ? len : 16;
        memcpy(b, p, n);
        *yh ^= ld64be(b); *yl ^= ld64be(b + 8);
        gf128_mul(yh, yl, g->hh, g->hl);
        p += n; len -= n;
    }
}

int gcm_setkey(gcm_key *g, const u8 *key, size_t len)
{
    u8 h[16] = { 0 };
    if (aes_setkey(&g->aes, key, len)) return -1;
    aes_encrypt(&g->aes, h, h);
    g->hh = ld64be(h); g->hl = ld64be(h + 8);
    return 0;
}

void gcm_start(gcm_stream *s, const gcm_key *g, const u8 *iv, size_t ivlen)
{
    memset(s, 0, sizeof *s);
    s->g = g;
    if (ivlen == 12) { memcpy(s->j0, iv, 12); s->j0[15] = 1; }
    else {
        u64 yh = 0, yl = 0;
        u8 lb[16] = { 0 };
        ghash_blocks(g, &yh, &yl, iv, ivlen);
        st64be(lb + 8, (u64)ivlen * 8);
        ghash_blocks(g, &yh, &yl, lb, 16);
        st64be(s->j0, yh); st64be(s->j0 + 8, yl);
    }
    memcpy(s->ctr, s->j0, 16);
    st32be(s->ctr + 12, ld32be(s->j0 + 12) + 1);
    s->ks_used = 16;
}

void gcm_aad(gcm_stream *s, const u8 *aad, size_t len)
{
    s->alen += len;
    while (len) {                                /* aad may come in pieces: keep a partial block */
        size_t k = 16 - (size_t)s->an < len ? 16 - (size_t)s->an : len;
        memcpy(s->abuf + s->an, aad, k);
        s->an += (int)k; aad += k; len -= k;
        if (s->an == 16) { ghash_blocks(s->g, &s->yh, &s->yl, s->abuf, 16); s->an = 0; }
    }
}

static void gcm_aad_flush(gcm_stream *s)
{
    if (s->aad_done) return;
    if (s->an) ghash_blocks(s->g, &s->yh, &s->yl, s->abuf, (size_t)s->an);
    s->an = 0;
    s->aad_done = 1;
}

/* data in any pieces; GHASH runs over whole ciphertext blocks (abuf holds a partial one) */
void gcm_crypt(gcm_stream *s, const u8 *in, u8 *out, size_t len, int encrypt)
{
    gcm_aad_flush(s);
    s->clen += len;
    while (len) {
        if (s->ks_used == 16) {
            if (len >= 64 && s->an == 0) {            /* fast path: whole blocks */
                size_t n = len & ~(size_t)15;
                if (!encrypt) ghash_blocks(s->g, &s->yh, &s->yl, in, n);
                aes_ctr32(&s->g->aes, s->ctr, in, out, n);
                if (encrypt) ghash_blocks(s->g, &s->yh, &s->yl, out, n);
                in += n; out += n; len -= n;
                continue;
            }
            u8 one[16];
            memset(one, 0, 16);
            aes_ctr32(&s->g->aes, s->ctr, one, s->ks, 16);
            s->ks_used = 0;
        }
        u8 c = encrypt ? (u8)(*in ^ s->ks[s->ks_used]) : *in;
        *out = (u8)(*in ^ s->ks[s->ks_used++]);
        s->abuf[s->an++] = c;
        if (s->an == 16) { ghash_blocks(s->g, &s->yh, &s->yl, s->abuf, 16); s->an = 0; }
        in++; out++; len--;
    }
}

void gcm_tag(gcm_stream *s, u8 tag[16])
{
    gcm_aad_flush(s);
    if (s->an) { ghash_blocks(s->g, &s->yh, &s->yl, s->abuf, (size_t)s->an); s->an = 0; }
    u8 lb[16], ek[16];
    st64be(lb, s->alen * 8); st64be(lb + 8, s->clen * 8);
    ghash_blocks(s->g, &s->yh, &s->yl, lb, 16);
    aes_encrypt(&s->g->aes, s->j0, ek);
    st64be(tag, s->yh); st64be(tag + 8, s->yl);
    for (int i = 0; i < 16; i++) tag[i] ^= ek[i];
    tls_wipe(s, sizeof *s);
}

void gcm_seal(const gcm_key *g, const u8 *iv, size_t ivlen, const u8 *aad, size_t alen,
              const u8 *in, size_t len, u8 *out, u8 *tag, size_t taglen)
{
    gcm_stream s;
    u8 t[16];
    gcm_start(&s, g, iv, ivlen);
    gcm_aad(&s, aad, alen);
    gcm_crypt(&s, in, out, len, 1);
    gcm_tag(&s, t);
    memcpy(tag, t, taglen > 16 ? 16 : taglen);
}

int gcm_open(const gcm_key *g, const u8 *iv, size_t ivlen, const u8 *aad, size_t alen,
             const u8 *in, size_t len, u8 *out, const u8 *tag, size_t taglen)
{
    gcm_stream s;
    u8 t[16];
    if (taglen > 16 || taglen < 12) return -1;
    gcm_start(&s, g, iv, ivlen);
    gcm_aad(&s, aad, alen);
    gcm_crypt(&s, in, out, len, 0);
    gcm_tag(&s, t);
    if (!ct_memeq(t, tag, taglen)) { memset(out, 0, len); return -1; }
    return 0;
}
