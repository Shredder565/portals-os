/*
 * x25519.c - X25519 Diffie-Hellman (RFC 7748): the Montgomery ladder over
 * GF(2^255 - 19) with five 51-bit limbs (64x64 -> 128-bit products). The
 * ladder swaps with masks, every step does the same work: constant time.
 */
#include "crypto.h"

typedef u64 fe[5];
#define M51 0x7FFFFFFFFFFFFull

static void fe_frombytes(fe h, const u8 s[32])
{
    u64 a = ld64le(s), b = ld64le(s + 8), c = ld64le(s + 16), d = ld64le(s + 24);
    h[0] = a & M51;
    h[1] = ((a >> 51) | (b << 13)) & M51;
    h[2] = ((b >> 38) | (c << 26)) & M51;
    h[3] = ((c >> 25) | (d << 39)) & M51;
    h[4] = (d >> 12) & M51;                      /* the top bit is ignored (RFC 7748 5) */
}

static void fe_carry(fe h)
{
    u64 c;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
    c = h[1] >> 51; h[1] &= M51; h[2] += c;
    c = h[2] >> 51; h[2] &= M51; h[3] += c;
    c = h[3] >> 51; h[3] &= M51; h[4] += c;
    c = h[4] >> 51; h[4] &= M51; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
}

static void fe_tobytes(u8 s[32], const fe f)
{
    fe h;
    memcpy(h, f, sizeof h);
    fe_carry(h);
    fe_carry(h);
    /* subtract p if h >= p: compute h + 19, see if it reaches 2^255 */
    u64 q = (h[0] + 19) >> 51;
    q = (h[1] + q) >> 51; q = (h[2] + q) >> 51; q = (h[3] + q) >> 51; q = (h[4] + q) >> 51;
    h[0] += 19 * q;
    u64 c;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
    c = h[1] >> 51; h[1] &= M51; h[2] += c;
    c = h[2] >> 51; h[2] &= M51; h[3] += c;
    c = h[3] >> 51; h[3] &= M51; h[4] += c;
    h[4] &= M51;
    st64le(s, h[0] | (h[1] << 51));
    st64le(s + 8, (h[1] >> 13) | (h[2] << 38));
    st64le(s + 16, (h[2] >> 26) | (h[3] << 25));
    st64le(s + 24, (h[3] >> 39) | (h[4] << 12));
}

static inline void fe_add(fe h, const fe f, const fe g) { for (int i = 0; i < 5; i++) h[i] = f[i] + g[i]; }
static inline void fe_sub(fe h, const fe f, const fe g)          /* + 2p so nothing goes negative */
{
    h[0] = f[0] + 0xFFFFFFFFFFFDAull - g[0];
    for (int i = 1; i < 5; i++) h[i] = f[i] + 0xFFFFFFFFFFFFEull - g[i];
    fe_carry(h);
}

static void fe_mul(fe h, const fe f, const fe g)
{
    u128 r0, r1, r2, r3, r4;
    u64 g1_19 = g[1] * 19, g2_19 = g[2] * 19, g3_19 = g[3] * 19, g4_19 = g[4] * 19;
    r0 = (u128)f[0] * g[0] + (u128)f[1] * g4_19 + (u128)f[2] * g3_19 + (u128)f[3] * g2_19 + (u128)f[4] * g1_19;
    r1 = (u128)f[0] * g[1] + (u128)f[1] * g[0] + (u128)f[2] * g4_19 + (u128)f[3] * g3_19 + (u128)f[4] * g2_19;
    r2 = (u128)f[0] * g[2] + (u128)f[1] * g[1] + (u128)f[2] * g[0] + (u128)f[3] * g4_19 + (u128)f[4] * g3_19;
    r3 = (u128)f[0] * g[3] + (u128)f[1] * g[2] + (u128)f[2] * g[1] + (u128)f[3] * g[0] + (u128)f[4] * g4_19;
    r4 = (u128)f[0] * g[4] + (u128)f[1] * g[3] + (u128)f[2] * g[2] + (u128)f[3] * g[1] + (u128)f[4] * g[0];
    u64 c;
    c = (u64)(r0 >> 51); h[0] = (u64)r0 & M51; r1 += c;
    c = (u64)(r1 >> 51); h[1] = (u64)r1 & M51; r2 += c;
    c = (u64)(r2 >> 51); h[2] = (u64)r2 & M51; r3 += c;
    c = (u64)(r3 >> 51); h[3] = (u64)r3 & M51; r4 += c;
    c = (u64)(r4 >> 51); h[4] = (u64)r4 & M51; h[0] += c * 19;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
}
static inline void fe_sq(fe h, const fe f) { fe_mul(h, f, f); }

static void fe_mul_small(fe h, const fe f, u64 k)
{
    u128 t;
    u64 c = 0;
    for (int i = 0; i < 5; i++) { t = (u128)f[i] * k + c; h[i] = (u64)t & M51; c = (u64)(t >> 51); }
    h[0] += c * 19;
    c = h[0] >> 51; h[0] &= M51; h[1] += c;
}

static void fe_inv(fe out, const fe z)          /* z^(p-2), p - 2 = 2^255 - 21 */
{
    fe r, t;
    memcpy(r, z, sizeof r);                      /* bits of p-2 from the top: 250 ones, then 01011 */
    for (int i = 253; i >= 0; i--) {
        fe_sq(t, r);
        int bit = i >= 5 ? 1 : ((0x0B >> i) & 1);
        if (bit) fe_mul(r, t, z); else memcpy(r, t, sizeof r);
    }
    memcpy(out, r, sizeof r);
}

static inline void fe_cswap(fe a, fe b, u64 bit)
{
    u64 m = ct_mask64(bit);
    for (int i = 0; i < 5; i++) { u64 x = (a[i] ^ b[i]) & m; a[i] ^= x; b[i] ^= x; }
}

void x25519(u8 out[32], const u8 scalar[32], const u8 point[32])
{
    u8 k[32];
    memcpy(k, scalar, 32);
    k[0] &= 248; k[31] &= 127; k[31] |= 64;
    fe x1, x2 = { 1 }, z2 = { 0 }, x3, z3 = { 1 }, a, aa, b, bb, e, c, d, da, cb, t;
    fe_frombytes(x1, point);
    memcpy(x3, x1, sizeof x3);
    u64 swap = 0;
    for (int i = 254; i >= 0; i--) {
        u64 bit = (k[i >> 3] >> (i & 7)) & 1;
        swap ^= bit;
        fe_cswap(x2, x3, swap); fe_cswap(z2, z3, swap);
        swap = bit;
        fe_add(a, x2, z2); fe_sq(aa, a);
        fe_sub(b, x2, z2); fe_sq(bb, b);
        fe_sub(e, aa, bb);
        fe_add(c, x3, z3); fe_sub(d, x3, z3);
        fe_mul(da, d, a); fe_mul(cb, c, b);
        fe_add(t, da, cb); fe_sq(x3, t);
        fe_sub(t, da, cb); fe_sq(t, t); fe_mul(z3, x1, t);
        fe_mul(x2, aa, bb);
        fe_mul_small(t, e, 121665); fe_add(t, aa, t); fe_mul(z2, e, t);
    }
    fe_cswap(x2, x3, swap); fe_cswap(z2, z3, swap);
    fe_inv(z2, z2);
    fe_mul(x2, x2, z2);
    fe_tobytes(out, x2);
    tls_wipe(k, sizeof k);
}

void x25519_base(u8 out[32], const u8 scalar[32])
{
    static const u8 nine[32] = { 9 };
    x25519(out, scalar, nine);
}

int x25519_shared(u8 out[32], const u8 scalar[32], const u8 peer[32])
{
    x25519(out, scalar, peer);
    u8 z = 0;
    for (int i = 0; i < 32; i++) z |= out[i];
    return z ? 0 : -1;
}
