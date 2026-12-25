/*
 * ec.c - the NIST prime curves P-256 and P-384 (FIPS 186-4, SEC 1): ECDH and
 * ECDSA with deterministic nonces (RFC 6979).
 *
 * Field and scalar arithmetic: Montgomery multiplication (CIOS) on 4 or 6
 * 64-bit limbs, reductions and conditional subtractions with masks.
 * Points: Jacobian coordinates, a = -3 formulas (dbl-2001-b, add-2007-bl).
 * Secret scalars: fixed 4-bit windows; the table entry is picked by reading
 * all 16 entries with masks. See crypto.h for the side-channel notes.
 */
#include "crypto.h"

#define ECL 6
typedef struct { int n; u64 p[ECL], m0, rr[ECL], one[ECL]; } mfield;
typedef struct { u64 x[ECL], y[ECL], z[ECL]; } jpoint;
typedef struct {
    int id, bytes;
    mfield fp, fn;
    u64 b[ECL];                                  /* Montgomery form */
    jpoint g;                                    /* Montgomery form, z = 1 */
    int ready;
} curve;

static curve curves[3];

/* ---- multi-precision helpers on n limbs ---------------------------------------- */
static void from_be(u64 *r, int n, const u8 *p, int len)     /* len <= 8n */
{
    for (int i = 0; i < n; i++) r[i] = 0;
    for (int i = 0; i < len; i++) {
        int bit = (len - 1 - i) * 8;
        r[bit / 64] |= (u64)p[i] << (bit % 64);
    }
}
static void to_be(u8 *p, int len, const u64 *r)
{
    for (int i = 0; i < len; i++) { int bit = (len - 1 - i) * 8; p[i] = (u8)(r[bit / 64] >> (bit % 64)); }
}
static u64 sub_n(u64 *r, const u64 *a, const u64 *b, int n)  /* returns borrow */
{
    u64 br = 0;
    for (int i = 0; i < n; i++) {
        u128 d = (u128)a[i] - b[i] - br;
        r[i] = (u64)d;
        br = (u64)(d >> 64) & 1;
    }
    return br;
}
static u64 add_n(u64 *r, const u64 *a, const u64 *b, int n)
{
    u64 c = 0;
    for (int i = 0; i < n; i++) { u128 s = (u128)a[i] + b[i] + c; r[i] = (u64)s; c = (u64)(s >> 64); }
    return c;
}
static void csel(u64 *r, const u64 *a, const u64 *b, int n, u64 mask)   /* mask ? a : b */
{
    for (int i = 0; i < n; i++) r[i] = (a[i] & mask) | (b[i] & ~mask);
}
static int is_zero_n(const u64 *a, int n) { u64 z = 0; for (int i = 0; i < n; i++) z |= a[i]; return z == 0; }
static u64 zero_mask(const u64 *a, int n)                     /* all ones if a == 0 */
{
    u64 z = 0;
    for (int i = 0; i < n; i++) z |= a[i];
    return ct_mask64(((z | (0 - z)) >> 63) ^ 1);
}
static int cmp_n(const u64 *a, const u64 *b, int n)          /* variable time */
{
    for (int i = n - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

/* ---- Montgomery field ------------------------------------------------------------------ */
static void mf_reduce_final(const mfield *f, u64 *r, const u64 *t, u64 hi)   /* t + hi*2^64n < 2p -> mod p */
{
    u64 d[ECL];
    u64 br = sub_n(d, t, f->p, f->n);
    u64 keep = ct_mask64((hi - br) >> 63);       /* hi = 0 and a borrow: t < p, keep t */
    csel(r, t, d, f->n, keep);
}

static void mf_mul(const mfield *f, u64 *r, const u64 *a, const u64 *b)
{
    int n = f->n;
    u64 t[ECL + 2] = { 0 };
    for (int i = 0; i < n; i++) {
        u64 c = 0;
        for (int j = 0; j < n; j++) { u128 s = (u128)a[j] * b[i] + t[j] + c; t[j] = (u64)s; c = (u64)(s >> 64); }
        u128 s = (u128)t[n] + c; t[n] = (u64)s; t[n + 1] = (u64)(s >> 64);
        u64 m = t[0] * f->m0;
        s = (u128)m * f->p[0] + t[0]; c = (u64)(s >> 64);
        for (int j = 1; j < n; j++) { s = (u128)m * f->p[j] + t[j] + c; t[j - 1] = (u64)s; c = (u64)(s >> 64); }
        s = (u128)t[n] + c; t[n - 1] = (u64)s; t[n] = t[n + 1] + (u64)(s >> 64);
    }
    mf_reduce_final(f, r, t, t[n]);
}
static void mf_add(const mfield *f, u64 *r, const u64 *a, const u64 *b)
{
    u64 t[ECL];
    u64 c = add_n(t, a, b, f->n);
    mf_reduce_final(f, r, t, c);
}
static void mf_sub(const mfield *f, u64 *r, const u64 *a, const u64 *b)
{
    u64 t[ECL], u[ECL];
    u64 br = sub_n(t, a, b, f->n);
    add_n(u, t, f->p, f->n);
    csel(r, u, t, f->n, ct_mask64(br));
}
static void mf_to(const mfield *f, u64 *r, const u64 *a) { mf_mul(f, r, a, f->rr); }
static void mf_from(const mfield *f, u64 *r, const u64 *a) { u64 one[ECL] = { 1 }; mf_mul(f, r, a, one); }
static void mf_pow(const mfield *f, u64 *r, const u64 *a, const u64 *e)   /* e public */
{
    u64 x[ECL];
    memcpy(x, f->one, sizeof x);
    for (int i = f->n * 64 - 1; i >= 0; i--) {
        mf_mul(f, x, x, x);
        if ((e[i / 64] >> (i % 64)) & 1) mf_mul(f, x, x, a);
    }
    memcpy(r, x, sizeof x);
}
static void mf_inv(const mfield *f, u64 *r, const u64 *a)     /* a^(p-2), p prime */
{
    u64 e[ECL], two[ECL] = { 2 };
    sub_n(e, f->p, two, f->n);
    mf_pow(f, r, a, e);
}

static void mf_init(mfield *f, int n, const u8 *p_be)
{
    f->n = n;
    from_be(f->p, n, p_be, n * 8);
    u64 x = f->p[0];                             /* Newton: x = p0^-1 mod 2^64 */
    for (int i = 0; i < 6; i++) x *= 2 - f->p[0] * x;
    f->m0 = 0 - x;
    u64 r[ECL] = { 1 };                          /* R^2 mod p by doubling 1 2*64n times */
    for (int i = 0; i < 2 * 64 * n; i++) {
        u64 c = add_n(r, r, r, n);
        mf_reduce_final(f, r, r, c);
        if (i == 64 * n - 1) memcpy(f->one, r, sizeof r);
    }
    memcpy(f->rr, r, sizeof r);
}

/* ---- curve constants (big-endian) ------------------------------------------------------- */
static const u8 P256_P[32] = { 0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                               0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff };
static const u8 P256_N[32] = { 0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                               0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51 };
static const u8 P256_B[32] = { 0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,0xb3,0xeb,0xbd,0x55,0x76,0x98,0x86,0xbc,
                               0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b };
static const u8 P256_GX[32] = { 0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,
                                0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96 };
static const u8 P256_GY[32] = { 0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,
                                0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5 };
static const u8 P384_P[48] = { 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                               0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xfe,
                               0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff };
static const u8 P384_N[48] = { 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                               0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xc7,0x63,0x4d,0x81,0xf4,0x37,0x2d,0xdf,
                               0x58,0x1a,0x0d,0xb2,0x48,0xb0,0xa7,0x7a,0xec,0xec,0x19,0x6a,0xcc,0xc5,0x29,0x73 };
static const u8 P384_B[48] = { 0xb3,0x31,0x2f,0xa7,0xe2,0x3e,0xe7,0xe4,0x98,0x8e,0x05,0x6b,0xe3,0xf8,0x2d,0x19,
                               0x18,0x1d,0x9c,0x6e,0xfe,0x81,0x41,0x12,0x03,0x14,0x08,0x8f,0x50,0x13,0x87,0x5a,
                               0xc6,0x56,0x39,0x8d,0x8a,0x2e,0xd1,0x9d,0x2a,0x85,0xc8,0xed,0xd3,0xec,0x2a,0xef };
static const u8 P384_GX[48] = { 0xaa,0x87,0xca,0x22,0xbe,0x8b,0x05,0x37,0x8e,0xb1,0xc7,0x1e,0xf3,0x20,0xad,0x74,
                                0x6e,0x1d,0x3b,0x62,0x8b,0xa7,0x9b,0x98,0x59,0xf7,0x41,0xe0,0x82,0x54,0x2a,0x38,
                                0x55,0x02,0xf2,0x5d,0xbf,0x55,0x29,0x6c,0x3a,0x54,0x5e,0x38,0x72,0x76,0x0a,0xb7 };
static const u8 P384_GY[48] = { 0x36,0x17,0xde,0x4a,0x96,0x26,0x2c,0x6f,0x5d,0x9e,0x98,0xbf,0x92,0x92,0xdc,0x29,
                                0xf8,0xf4,0x1d,0xbd,0x28,0x9a,0x14,0x7c,0xe9,0xda,0x31,0x13,0xb5,0xf0,0xb8,0xc0,
                                0x0a,0x60,0xb1,0xce,0x1d,0x7e,0x81,0x9d,0x7a,0x43,0x1d,0x7c,0x90,0xea,0x0e,0x5f };

static const curve *get_curve(int id)
{
    if (id != EC_P256 && id != EC_P384) return NULL;
    curve *c = &curves[id];
    if (__atomic_load_n(&c->ready, __ATOMIC_ACQUIRE)) return c;
    int bytes = id == EC_P256 ? 32 : 48, n = bytes / 8;
    const u8 *P = id == EC_P256 ? P256_P : P384_P, *N = id == EC_P256 ? P256_N : P384_N;
    const u8 *B = id == EC_P256 ? P256_B : P384_B, *GX = id == EC_P256 ? P256_GX : P384_GX, *GY = id == EC_P256 ? P256_GY : P384_GY;
    curve t;
    memset(&t, 0, sizeof t);
    t.id = id; t.bytes = bytes;
    mf_init(&t.fp, n, P);
    mf_init(&t.fn, n, N);
    u64 v[ECL];
    from_be(v, n, B, bytes); mf_to(&t.fp, t.b, v);
    from_be(v, n, GX, bytes); mf_to(&t.fp, t.g.x, v);
    from_be(v, n, GY, bytes); mf_to(&t.fp, t.g.y, v);
    memcpy(t.g.z, t.fp.one, sizeof t.g.z);
    /* racing threads write the same values; ready goes last, when all the rest is there */
    memcpy(c, &t, __builtin_offsetof(curve, ready));
    __atomic_store_n(&c->ready, 1, __ATOMIC_RELEASE);
    return c;
}

int ec_size(int id) { return id == EC_P256 ? 32 : id == EC_P384 ? 48 : 0; }

/* ---- points ---------------------------------------------------------------------------------- */
static void pt_double(const curve *c, jpoint *r, const jpoint *p)
{
    const mfield *f = &c->fp;
    u64 delta[ECL], gamma[ECL], beta[ECL], alpha[ECL], t1[ECL], t2[ECL], x3[ECL], y3[ECL], z3[ECL];
    mf_mul(f, delta, p->z, p->z);
    mf_mul(f, gamma, p->y, p->y);
    mf_mul(f, beta, p->x, gamma);
    mf_sub(f, t1, p->x, delta);
    mf_add(f, t2, p->x, delta);
    mf_mul(f, alpha, t1, t2);
    mf_add(f, t1, alpha, alpha); mf_add(f, alpha, t1, alpha);           /* alpha = 3 (x - d)(x + d) */
    mf_mul(f, x3, alpha, alpha);
    mf_add(f, t1, beta, beta); mf_add(f, t1, t1, t1); mf_add(f, t2, t1, t1);   /* t1 = 4 beta, t2 = 8 beta */
    mf_sub(f, x3, x3, t2);
    mf_add(f, z3, p->y, p->z); mf_mul(f, z3, z3, z3); mf_sub(f, z3, z3, gamma); mf_sub(f, z3, z3, delta);
    mf_sub(f, t1, t1, x3); mf_mul(f, y3, alpha, t1);
    mf_mul(f, t2, gamma, gamma); mf_add(f, t2, t2, t2); mf_add(f, t2, t2, t2); mf_add(f, t2, t2, t2);
    mf_sub(f, y3, y3, t2);
    memcpy(r->x, x3, sizeof x3); memcpy(r->y, y3, sizeof y3); memcpy(r->z, z3, sizeof z3);
}

/* r = p + q (both may be infinity: handled with masks); *same set if p == q (h = 0, rr = 0) */
static void pt_add(const curve *c, jpoint *r, const jpoint *p, const jpoint *q, int *same)
{
    const mfield *f = &c->fp;
    int n = f->n;
    u64 z1z1[ECL], z2z2[ECL], u1[ECL], u2[ECL], s1[ECL], s2[ECL], h[ECL], i[ECL], j[ECL], rr[ECL], v[ECL], t[ECL];
    jpoint o;
    mf_mul(f, z1z1, p->z, p->z);
    mf_mul(f, z2z2, q->z, q->z);
    mf_mul(f, u1, p->x, z2z2);
    mf_mul(f, u2, q->x, z1z1);
    mf_mul(f, s1, p->y, q->z); mf_mul(f, s1, s1, z2z2);
    mf_mul(f, s2, q->y, p->z); mf_mul(f, s2, s2, z1z1);
    mf_sub(f, h, u2, u1);
    mf_add(f, i, h, h); mf_mul(f, i, i, i);
    mf_mul(f, j, h, i);
    mf_sub(f, rr, s2, s1); mf_add(f, rr, rr, rr);
    mf_mul(f, v, u1, i);
    mf_mul(f, o.x, rr, rr); mf_sub(f, o.x, o.x, j); mf_sub(f, o.x, o.x, v); mf_sub(f, o.x, o.x, v);
    mf_sub(f, t, v, o.x); mf_mul(f, o.y, rr, t);
    mf_mul(f, t, s1, j); mf_add(f, t, t, t); mf_sub(f, o.y, o.y, t);
    mf_add(f, t, p->z, q->z); mf_mul(f, t, t, t); mf_sub(f, t, t, z1z1); mf_sub(f, t, t, z2z2); mf_mul(f, o.z, t, h);
    u64 pinf = zero_mask(p->z, n), qinf = zero_mask(q->z, n);
    if (same) *same = (int)(~pinf & ~qinf & zero_mask(h, n) & zero_mask(rr, n) & 1);
    csel(o.x, q->x, o.x, n, pinf); csel(o.y, q->y, o.y, n, pinf); csel(o.z, q->z, o.z, n, pinf);
    csel(o.x, p->x, o.x, n, qinf); csel(o.y, p->y, o.y, n, qinf); csel(o.z, p->z, o.z, n, qinf);
    *r = o;
}

/* variable-time add for public points: falls back to doubling */
static void pt_add_vt(const curve *c, jpoint *r, const jpoint *p, const jpoint *q)
{
    int same;
    jpoint t;
    pt_add(c, &t, p, q, &same);
    if (same) pt_double(c, &t, p);
    *r = t;
}

/* r = k * p; k big-endian, c->bytes long */
static void pt_mul(const curve *c, jpoint *r, const u8 *k, const jpoint *p)
{
    jpoint tab[16], acc, sel;
    int n = c->fp.n;
    memset(&tab[0], 0, sizeof tab[0]);          /* infinity: z = 0 */
    tab[1] = *p;
    for (int i = 2; i < 16; i++) {
        if (i & 1) pt_add_vt(c, &tab[i], &tab[i - 1], p);
        else pt_double(c, &tab[i], &tab[i / 2]);
    }
    memset(&acc, 0, sizeof acc);
    for (int i = 0; i < c->bytes * 2; i++) {
        u32 w = (k[i / 2] >> (i & 1 ? 0 : 4)) & 15;
        if (i) for (int d = 0; d < 4; d++) pt_double(c, &acc, &acc);
        memset(&sel, 0, sizeof sel);
        for (u32 e = 0; e < 16; e++) {           /* read every entry */
            u64 m = ct_mask64(((e ^ w) - 1) >> 31);
            for (int l = 0; l < n; l++) { sel.x[l] |= tab[e].x[l] & m; sel.y[l] |= tab[e].y[l] & m; sel.z[l] |= tab[e].z[l] & m; }
        }
        pt_add(c, &acc, &acc, &sel, NULL);
    }
    *r = acc;
    tls_wipe(tab, sizeof tab); tls_wipe(&sel, sizeof sel);
}

static int pt_affine(const curve *c, const jpoint *p, u64 *x, u64 *y)   /* normal (not Montgomery) form; -1 if infinity */
{
    const mfield *f = &c->fp;
    if (is_zero_n(p->z, f->n)) return -1;
    u64 zi[ECL], zi2[ECL], t[ECL];
    mf_inv(f, zi, p->z);
    mf_mul(f, zi2, zi, zi);
    mf_mul(f, t, p->x, zi2); mf_from(f, x, t);
    if (y) { mf_mul(f, zi2, zi2, zi); mf_mul(f, t, p->y, zi2); mf_from(f, y, t); }
    return 0;
}

static int pt_decode(const curve *c, jpoint *p, const u8 *pub, size_t len)
{
    const mfield *f = &c->fp;
    int b = c->bytes, n = f->n;
    if (len != (size_t)(1 + 2 * b) || pub[0] != 4) return -1;
    u64 x[ECL], y[ECL], lhs[ECL], rhs[ECL], t[ECL];
    from_be(x, n, pub + 1, b);
    from_be(y, n, pub + 1 + b, b);
    if (cmp_n(x, f->p, n) >= 0 || cmp_n(y, f->p, n) >= 0) return -1;
    mf_to(f, p->x, x); mf_to(f, p->y, y);
    memcpy(p->z, f->one, sizeof p->z);
    mf_mul(f, lhs, p->y, p->y);                  /* y^2 = x^3 - 3x + b */
    mf_mul(f, rhs, p->x, p->x); mf_mul(f, rhs, rhs, p->x);
    mf_add(f, t, p->x, p->x); mf_add(f, t, t, p->x);
    mf_sub(f, rhs, rhs, t); mf_add(f, rhs, rhs, c->b);
    return cmp_n(lhs, rhs, n) == 0 ? 0 : -1;
}

static void pt_encode(const curve *c, const u64 *x, const u64 *y, u8 *pub)
{
    pub[0] = 4;
    to_be(pub + 1, c->bytes, x);
    to_be(pub + 1 + c->bytes, c->bytes, y);
}

/* scalar in [1, n-1]? */
static int scalar_ok(const curve *c, const u8 *k)
{
    u64 v[ECL];
    from_be(v, c->fn.n, k, c->bytes);
    return !is_zero_n(v, c->fn.n) && cmp_n(v, c->fn.p, c->fn.n) < 0;
}

/* ---- public API -------------------------------------------------------------------------------- */
int ec_check_pub(int id, const u8 *pub, size_t len)
{
    const curve *c = get_curve(id);
    jpoint p;
    return c && !pt_decode(c, &p, pub, len) ? 0 : -1;
}

int ec_pubkey(int id, const u8 *priv, u8 *pub)
{
    const curve *c = get_curve(id);
    if (!c || !scalar_ok(c, priv)) return -1;
    jpoint r;
    u64 x[ECL], y[ECL];
    pt_mul(c, &r, priv, &c->g);
    if (pt_affine(c, &r, x, y)) return -1;
    pt_encode(c, x, y, pub);
    return 0;
}

int ec_keygen(int id, u8 *priv, u8 *pub)
{
    const curve *c = get_curve(id);
    if (!c) return -1;
    for (int tries = 0; tries < 64; tries++) {
        tls_random(priv, (size_t)c->bytes);
        if (scalar_ok(c, priv)) return ec_pubkey(id, priv, pub);
    }
    return -1;
}

int ec_ecdh(int id, const u8 *priv, const u8 *peer, size_t plen, u8 *shared)
{
    const curve *c = get_curve(id);
    jpoint p, r;
    u64 x[ECL];
    if (!c || pt_decode(c, &p, peer, plen) || !scalar_ok(c, priv)) return -1;
    pt_mul(c, &r, priv, &p);
    if (pt_affine(c, &r, x, NULL)) return -1;
    to_be(shared, c->bytes, x);
    tls_wipe(x, sizeof x); tls_wipe(&r, sizeof r);
    return 0;
}

/* bits2int(hash) mod n, as a normal-form integer */
static void hash_to_scalar(const curve *c, const u8 *hash, size_t hlen, u64 *e)
{
    u8 b[EC_MAX_BYTES];
    int nb = c->bytes;
    memset(b, 0, sizeof b);
    if (hlen >= (size_t)nb) memcpy(b, hash, (size_t)nb);
    else memcpy(b + nb - hlen, hash, hlen);
    from_be(e, c->fn.n, b, nb);
    u64 d[ECL];
    u64 br = sub_n(d, e, c->fn.p, c->fn.n);
    csel(e, e, d, c->fn.n, ct_mask64(br));       /* e < 2n: one subtraction */
}

int ecdsa_sign(int id, const u8 *priv, const u8 *hash, size_t hlen, int hash_id, u8 *r_out, u8 *s_out)
{
    const curve *c = get_curve(id);
    if (!c || !scalar_ok(c, priv)) return -1;
    const hash_desc *H = hash_get(hash_id) ? hash_get(hash_id) : hash_get(HASH_SHA256);
    const mfield *fn = &c->fn;
    int nb = c->bytes, n = fn->n, hs = (int)H->size;
    u64 e[ECL];
    u8 h1[EC_MAX_BYTES], V[HASH_MAX], K[HASH_MAX], k[EC_MAX_BYTES], zero = 0, one = 1;
    hash_to_scalar(c, hash, hlen, e);
    to_be(h1, nb, e);                            /* bits2octets */
    /* RFC 6979 3.2 */
    memset(V, 1, (size_t)hs); memset(K, 0, (size_t)hs);
    for (int round = 0; round < 2; round++) {
        hmac_ctx m;
        hmac_init(&m, H, K, (size_t)hs);
        hmac_update(&m, V, (size_t)hs);
        hmac_update(&m, round ? &one : &zero, 1);
        hmac_update(&m, priv, (size_t)nb);
        hmac_update(&m, h1, (size_t)nb);
        hmac_final(&m, K);
        hmac(H, K, (size_t)hs, V, (size_t)hs, V);
    }
    for (int tries = 0; tries < 64; tries++) {
        int got = 0;
        while (got < nb) {
            hmac(H, K, (size_t)hs, V, (size_t)hs, V);
            int take = nb - got < hs ? nb - got : hs;
            memcpy(k + got, V, (size_t)take);
            got += take;
        }
        if (scalar_ok(c, k)) {
            jpoint R;
            u64 x[ECL], r[ECL], d[ECL], km[ECL], kinv[ECL], rm[ECL], dm[ECL], em[ECL], s[ECL], t[ECL];
            pt_mul(c, &R, k, &c->g);
            if (!pt_affine(c, &R, x, NULL)) {
                u64 br = sub_n(t, x, fn->p, n);              /* r = x mod n */
                csel(r, x, t, n, ct_mask64(br));
                from_be(d, n, priv, nb);
                from_be(km, n, k, nb);
                mf_to(fn, km, km); mf_inv(fn, kinv, km);
                mf_to(fn, rm, r); mf_to(fn, dm, d); mf_to(fn, em, e);
                mf_mul(fn, t, rm, dm); mf_add(fn, t, t, em); mf_mul(fn, s, t, kinv);
                mf_from(fn, s, s);
                tls_wipe(d, sizeof d); tls_wipe(dm, sizeof dm); tls_wipe(km, sizeof km); tls_wipe(kinv, sizeof kinv);
                if (!is_zero_n(r, n) && !is_zero_n(s, n)) {
                    to_be(r_out, nb, r); to_be(s_out, nb, s);
                    tls_wipe(k, sizeof k); tls_wipe(K, sizeof K);
                    return 0;
                }
            }
        }
        hmac_ctx m;
        hmac_init(&m, H, K, (size_t)hs); hmac_update(&m, V, (size_t)hs); hmac_update(&m, &zero, 1); hmac_final(&m, K);
        hmac(H, K, (size_t)hs, V, (size_t)hs, V);
    }
    return -1;
}

int ecdsa_verify(int id, const u8 *pub, size_t plen, const u8 *hash, size_t hlen, const u8 *r_in, const u8 *s_in)
{
    const curve *c = get_curve(id);
    if (!c) return -1;
    const mfield *fn = &c->fn;
    int nb = c->bytes, n = fn->n;
    jpoint Q, A, B, X;
    if (pt_decode(c, &Q, pub, plen) || !scalar_ok(c, r_in) || !scalar_ok(c, s_in)) return -1;
    u64 e[ECL], r[ECL], s[ECL], w[ECL], u1[ECL], u2[ECL], x[ECL], t[ECL];
    u8 b1[EC_MAX_BYTES], b2[EC_MAX_BYTES];
    hash_to_scalar(c, hash, hlen, e);
    from_be(r, n, r_in, nb); from_be(s, n, s_in, nb);
    mf_to(fn, s, s); mf_inv(fn, w, s);
    mf_to(fn, e, e); mf_mul(fn, u1, e, w); mf_from(fn, u1, u1);
    mf_to(fn, t, r); mf_mul(fn, u2, t, w); mf_from(fn, u2, u2);
    to_be(b1, nb, u1); to_be(b2, nb, u2);
    pt_mul(c, &A, b1, &c->g);
    pt_mul(c, &B, b2, &Q);
    pt_add_vt(c, &X, &A, &B);
    if (pt_affine(c, &X, x, NULL)) return -1;
    if (sub_n(t, x, fn->p, n) == 0) memcpy(x, t, sizeof x);    /* x mod n */
    return cmp_n(x, r, n) == 0 ? 0 : -1;
}

/* ---- DER signatures: SEQUENCE { INTEGER r, INTEGER s } ------------------------------------------- */
static int der_int(u8 *out, const u8 *v, int size)
{
    int i = 0;
    while (i < size - 1 && !v[i]) i++;
    int len = size - i, pad = v[i] >> 7;
    out[0] = 2; out[1] = (u8)(len + pad);
    if (pad) out[2] = 0;
    memcpy(out + 2 + pad, v + i, (size_t)len);
    return 2 + pad + len;
}

int ecdsa_sig_to_der(const u8 *r, const u8 *s, int size, u8 *out)
{
    u8 tmp[2 * (EC_MAX_BYTES + 3)];
    int n = der_int(tmp, r, size);
    n += der_int(tmp + n, s, size);
    int k = 0;
    out[k++] = 0x30;
    if (n >= 128) out[k++] = 0x81;
    out[k++] = (u8)n;
    memcpy(out + k, tmp, (size_t)n);
    return k + n;
}

static int read_der_int(const u8 **p, const u8 *end, u8 *out, int size)
{
    if (end - *p < 2 || (*p)[0] != 2) return -1;
    int len = (*p)[1];
    const u8 *v = *p + 2;
    if (len < 1 || len > 127 || end - v < len) return -1;
    if (v[0] & 0x80) return -1;                    /* negative */
    if (len > 1 && !v[0] && !(v[1] & 0x80)) return -1;   /* not minimal */
    while (len > 0 && !v[0]) { v++; len--; }
    if (len > size) return -1;
    memset(out, 0, (size_t)size);
    memcpy(out + size - len, v, (size_t)len);
    *p = v + len;
    return 0;
}

int ecdsa_sig_from_der(const u8 *der, size_t len, int size, u8 *r, u8 *s)
{
    const u8 *p = der, *end = der + len;
    if (len < 8 || p[0] != 0x30) return -1;
    size_t sl;
    if (p[1] < 128) { sl = p[1]; p += 2; }
    else if (p[1] == 0x81 && p[2] >= 128) { sl = p[2]; p += 3; }
    else return -1;
    if ((size_t)(end - p) != sl) return -1;
    if (read_der_int(&p, end, r, size) || read_der_int(&p, end, s, size) || p != end) return -1;
    return 0;
}
