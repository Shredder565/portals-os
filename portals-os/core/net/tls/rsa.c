/*
 * rsa.c - big integers (64-bit limbs, Montgomery multiplication) and RSA
 * (RFC 8017): RSASP1/RSAVP1, PKCS #1 v1.5 and PSS signatures.
 *
 * Private key operations use the CRT, base blinding (r^e * c), fixed 4-bit
 * window exponentiation with whole-table masked reads, and check the result
 * with the public exponent before releasing it (fault attacks). Public-key
 * operations (signature verification) are variable time.
 */
#include "crypto.h"

#define K BN_MAX_LIMBS

/* ---- basic operations on limb arrays ---------------------------------------- */
static u64 l_add(u64 *r, const u64 *a, const u64 *b, int n)
{
    u64 c = 0;
    for (int i = 0; i < n; i++) { u128 s = (u128)a[i] + b[i] + c; r[i] = (u64)s; c = (u64)(s >> 64); }
    return c;
}
static u64 l_sub(u64 *r, const u64 *a, const u64 *b, int n)
{
    u64 br = 0;
    for (int i = 0; i < n; i++) { u128 d = (u128)a[i] - b[i] - br; r[i] = (u64)d; br = (u64)(d >> 64) & 1; }
    return br;
}
static void l_sel(u64 *r, const u64 *a, const u64 *b, int n, u64 m) { for (int i = 0; i < n; i++) r[i] = (a[i] & m) | (b[i] & ~m); }
static int l_cmp(const u64 *a, const u64 *b, int n)
{
    for (int i = n - 1; i >= 0; i--) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
static int l_iszero(const u64 *a, int n) { u64 z = 0; for (int i = 0; i < n; i++) z |= a[i]; return !z; }

void bn_from_bytes(bn *a, const u8 *p, size_t len)
{
    while (len && !*p) { p++; len--; }
    memset(a, 0, sizeof *a);
    if (len > K * 8) len = K * 8;
    for (size_t i = 0; i < len; i++) {
        size_t bit = (len - 1 - i) * 8;
        a->d[bit / 64] |= (u64)p[i] << (bit % 64);
    }
    a->n = (int)((len + 7) / 8);
}

int bn_to_bytes(const bn *a, u8 *p, size_t len)
{
    if ((size_t)(bn_bits(a) + 7) / 8 > len) return -1;
    for (size_t i = 0; i < len; i++) {
        size_t bit = (len - 1 - i) * 8;
        p[i] = bit / 64 < (size_t)a->n ? (u8)(a->d[bit / 64] >> (bit % 64)) : 0;
    }
    return 0;
}

int bn_bits(const bn *a)
{
    for (int i = a->n - 1; i >= 0; i--)
        if (a->d[i]) { int b = 64; while (!(a->d[i] >> (b - 1))) b--; return i * 64 + b; }
    return 0;
}

int bn_cmp(const bn *a, const bn *b)
{
    int n = a->n > b->n ? a->n : b->n;
    for (int i = n - 1; i >= 0; i--) {
        u64 x = i < a->n ? a->d[i] : 0, y = i < b->n ? b->d[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

/* ---- Montgomery context -------------------------------------------------------- */
typedef struct { int k; u64 m[K], m0, rr[K], one[K]; } mont;

/* r = x mod m for an x of xn limbs (bit by bit; time depends only on the sizes) */
static void l_mod(u64 *r, const u64 *x, int xn, const u64 *m, int k)
{
    u64 t[K + 1], d[K + 1], mm[K + 1];
    memset(t, 0, sizeof t);
    memcpy(mm, m, (size_t)k * 8); mm[k] = 0;
    for (int i = xn * 64 - 1; i >= 0; i--) {
        u64 top = 0;
        for (int j = 0; j <= k; j++) { u64 nt = t[j] >> 63; t[j] = (t[j] << 1) | top; top = nt; }
        t[0] |= (x[i / 64] >> (i % 64)) & 1;
        u64 br = l_sub(d, t, mm, k + 1);
        l_sel(t, t, d, k + 1, ct_mask64(br));
    }
    memcpy(r, t, (size_t)k * 8);
}

static int mont_init(mont *c, const bn *m)
{
    int k = m->n;
    while (k > 0 && !m->d[k - 1]) k--;
    if (k == 0 || !(m->d[0] & 1)) return -1;
    c->k = k;
    memset(c->m, 0, sizeof c->m);
    memcpy(c->m, m->d, (size_t)k * 8);
    u64 x = c->m[0];
    for (int i = 0; i < 6; i++) x *= 2 - c->m[0] * x;
    c->m0 = 0 - x;
    u64 big[2 * K + 1];                          /* R mod m and R^2 mod m */
    memset(big, 0, sizeof big);
    big[k] = 1;
    l_mod(c->one, big, k + 1, c->m, k);
    big[k] = 0; big[2 * k] = 1;
    l_mod(c->rr, big, 2 * k + 1, c->m, k);
    return 0;
}

static void mont_mul(const mont *c, u64 *r, const u64 *a, const u64 *b)
{
    int k = c->k;
    u64 t[K + 2];
    memset(t, 0, (size_t)(k + 2) * 8);
    for (int i = 0; i < k; i++) {
        u64 cy = 0;
        for (int j = 0; j < k; j++) { u128 s = (u128)a[j] * b[i] + t[j] + cy; t[j] = (u64)s; cy = (u64)(s >> 64); }
        u128 s = (u128)t[k] + cy; t[k] = (u64)s; t[k + 1] = (u64)(s >> 64);
        u64 m = t[0] * c->m0;
        s = (u128)m * c->m[0] + t[0]; cy = (u64)(s >> 64);
        for (int j = 1; j < k; j++) { s = (u128)m * c->m[j] + t[j] + cy; t[j - 1] = (u64)s; cy = (u64)(s >> 64); }
        s = (u128)t[k] + cy; t[k - 1] = (u64)s; t[k] = t[k + 1] + (u64)(s >> 64);
    }
    u64 d[K];
    u64 br = l_sub(d, t, c->m, k);
    u64 keep = ct_mask64((t[k] - br) >> 63);
    l_sel(r, t, d, k, keep);
}

/* r = base^e mod m; base < m (k limbs). ct: fixed windows, masked table reads */
static void mont_exp(const mont *c, u64 *r, const u64 *base, const u64 *e, int en, int ct)
{
    int k = c->k;
    static const int W = 16;
    u64 (*tab)[K] = tls_alloc(sizeof(u64[K]) * 16);
    u64 acc[K], sel[K];
    if (!tab) { memset(r, 0, (size_t)k * 8); return; }
    memcpy(tab[0], c->one, (size_t)k * 8);
    mont_mul(c, tab[1], base, c->rr);
    for (int i = 2; i < W; i++) mont_mul(c, tab[i], tab[i - 1], tab[1]);
    memcpy(acc, c->one, (size_t)k * 8);
    int top = en * 16 - 1;
    if (!ct) while (top > 0 && !((e[top / 16] >> ((top % 16) * 4)) & 15)) top--;
    for (int i = top; i >= 0; i--) {
        u32 w = (u32)(e[i / 16] >> ((i % 16) * 4)) & 15;
        for (int s = 0; s < 4; s++) mont_mul(c, acc, acc, acc);
        if (ct) {
            memset(sel, 0, (size_t)k * 8);
            for (u32 t = 0; t < 16; t++) {
                u64 m = ct_mask64(((t ^ w) - 1) >> 31);
                for (int l = 0; l < k; l++) sel[l] |= tab[t][l] & m;
            }
            mont_mul(c, acc, acc, sel);
        } else if (w) mont_mul(c, acc, acc, tab[w]);
    }
    u64 one[K];
    memset(one, 0, (size_t)k * 8); one[0] = 1;
    mont_mul(c, r, acc, one);
    tls_wipe(tab, sizeof(u64[K]) * 16); tls_free(tab);
    tls_wipe(acc, sizeof acc); tls_wipe(sel, sizeof sel);
}

/* full product r = a * b */
static void l_mul(u64 *r, const u64 *a, int an, const u64 *b, int bn_)
{
    memset(r, 0, (size_t)(an + bn_) * 8);
    for (int i = 0; i < an; i++) {
        u64 c = 0;
        for (int j = 0; j < bn_; j++) { u128 s = (u128)a[i] * b[j] + r[i + j] + c; r[i + j] = (u64)s; c = (u64)(s >> 64); }
        r[i + bn_] = c;
    }
}

/* a^-1 mod m (m odd), binary extended Euclid; variable time (used on random blinding values) */
static int l_inv(u64 *r, const u64 *a, const u64 *m, int k)
{
    u64 u[K + 1], v[K + 1], x1[K + 1], x2[K + 1], mm[K + 1];
    int n = k + 1;
    memset(u, 0, sizeof u); memset(v, 0, sizeof v); memset(x1, 0, sizeof x1); memset(x2, 0, sizeof x2); memset(mm, 0, sizeof mm);
    memcpy(u, a, (size_t)k * 8); memcpy(v, m, (size_t)k * 8); memcpy(mm, m, (size_t)k * 8);
    x1[0] = 1;
    u64 one[K + 1];
    memset(one, 0, sizeof one); one[0] = 1;
    if (l_iszero(u, n)) return -1;
    for (int guard = 0; guard < 64 * 2 * K * 2; guard++) {
        if (!l_cmp(u, one, n) || !l_cmp(v, one, n)) break;
        while (!(u[0] & 1)) {
            for (int i = 0; i < n; i++) u[i] = (u[i] >> 1) | (i + 1 < n ? u[i + 1] << 63 : 0);
            if (x1[0] & 1) l_add(x1, x1, mm, n);
            for (int i = 0; i < n; i++) x1[i] = (x1[i] >> 1) | (i + 1 < n ? x1[i + 1] << 63 : 0);
        }
        while (!(v[0] & 1)) {
            for (int i = 0; i < n; i++) v[i] = (v[i] >> 1) | (i + 1 < n ? v[i + 1] << 63 : 0);
            if (x2[0] & 1) l_add(x2, x2, mm, n);
            for (int i = 0; i < n; i++) x2[i] = (x2[i] >> 1) | (i + 1 < n ? x2[i + 1] << 63 : 0);
        }
        if (l_cmp(u, v, n) >= 0) { l_sub(u, u, v, n); if (l_sub(x1, x1, x2, n)) l_add(x1, x1, mm, n); }
        else { l_sub(v, v, u, n); if (l_sub(x2, x2, x1, n)) l_add(x2, x2, mm, n); }
        if (l_iszero(u, n) || l_iszero(v, n)) return -1;   /* not coprime */
    }
    const u64 *res = !l_cmp(u, one, n) ? x1 : x2;
    if (l_cmp(u, one, n) && l_cmp(v, one, n)) return -1;
    l_mod(r, res, n, m, k);
    return 0;
}

/* ---- RSA primitives ---------------------------------------------------------------------- */
int rsa_public(const rsa_key *key, const u8 *in, u8 *out)
{
    mont c;
    bn x;
    if (mont_init(&c, &key->n)) return -1;
    bn_from_bytes(&x, in, (size_t)key->bytes);
    if (bn_cmp(&x, &key->n) >= 0) return -1;
    u64 r[K];
    mont_exp(&c, r, x.d, key->e.d, key->e.n ? key->e.n : 1, 0);
    bn y;
    memset(&y, 0, sizeof y);
    memcpy(y.d, r, (size_t)c.k * 8); y.n = c.k;
    return bn_to_bytes(&y, out, (size_t)key->bytes);
}

int rsa_private(const rsa_key *key, const u8 *in, u8 *out)
{
    if (!key->p.n || !key->q.n) return -1;
    mont cn, cp, cq;
    if (mont_init(&cn, &key->n) || mont_init(&cp, &key->p) || mont_init(&cq, &key->q)) return -1;
    int k = cn.k, kp = cp.k, kq = cq.k;
    bn x;
    bn_from_bytes(&x, in, (size_t)key->bytes);
    if (bn_cmp(&x, &key->n) >= 0) return -1;
    u64 c[K], rnd[K], re[K], rinv[K], t[K], m1[K], m2[K], h[K], prod[2 * K];
    memset(c, 0, sizeof c); memcpy(c, x.d, (size_t)k * 8);
    memset(h, 0, sizeof h);
    /* blinding: c' = c * r^e mod n */
    for (int tries = 0;; tries++) {
        u8 rb[K * 8];
        tls_random(rb, (size_t)key->bytes);
        bn rr_;
        bn_from_bytes(&rr_, rb, (size_t)key->bytes);
        memset(rnd, 0, sizeof rnd);
        l_mod(rnd, rr_.d, rr_.n ? rr_.n : 1, cn.m, k);
        if (!l_iszero(rnd, k) && !l_inv(rinv, rnd, cn.m, k)) break;
        if (tries > 8) return -1;
    }
    mont_exp(&cn, re, rnd, key->e.d, key->e.n, 0);
    mont_mul(&cn, t, c, cn.rr); mont_mul(&cn, t, t, re);          /* t = c * re (normal form) */
    /* CRT */
    u64 cpart[K];
    l_mod(cpart, t, k, cp.m, kp);
    mont_exp(&cp, m1, cpart, key->dp.d, key->dp.n, 1);
    l_mod(cpart, t, k, cq.m, kq);
    mont_exp(&cq, m2, cpart, key->dq.d, key->dq.n, 1);
    u64 m2p[K], qinv[K];
    memset(m2p, 0, sizeof m2p);
    l_mod(m2p, m2, kq, cp.m, kp);
    u64 br = l_sub(h, m1, m2p, kp);                                 /* h = (m1 - m2) mod p */
    u64 hp[K];
    l_add(hp, h, cp.m, kp);
    l_sel(h, hp, h, kp, ct_mask64(br));
    memset(qinv, 0, sizeof qinv);
    l_mod(qinv, key->qinv.d, key->qinv.n ? key->qinv.n : 1, cp.m, kp);
    mont_mul(&cp, h, h, cp.rr); mont_mul(&cp, h, h, qinv);          /* h = qinv * h mod p */
    l_mul(prod, h, kp, cq.m, kq);                                   /* m = m2 + h * q */
    u64 m2x[2 * K];
    memset(m2x, 0, sizeof m2x); memcpy(m2x, m2, (size_t)kq * 8);
    l_add(prod, prod, m2x, kp + kq);
    u64 m[K];
    memset(m, 0, sizeof m);
    memcpy(m, prod, (size_t)(kp + kq < k ? kp + kq : k) * 8);
    /* unblind: m * r^-1 mod n */
    mont_mul(&cn, m, m, cn.rr); mont_mul(&cn, m, m, rinv);
    /* check: m^e == c */
    u64 chk[K];
    mont_exp(&cn, chk, m, key->e.d, key->e.n, 0);
    int bad = l_cmp(chk, c, k) != 0;
    bn y;
    memset(&y, 0, sizeof y);
    memcpy(y.d, m, (size_t)k * 8); y.n = k;
    int r = bad ? -1 : bn_to_bytes(&y, out, (size_t)key->bytes);
    tls_wipe(m1, sizeof m1); tls_wipe(m2, sizeof m2); tls_wipe(h, sizeof h); tls_wipe(prod, sizeof prod);
    tls_wipe(m, sizeof m); tls_wipe(&y, sizeof y); tls_wipe(cpart, sizeof cpart);
    return r;
}

int rsa_complete_key(rsa_key *k)
{
    k->bytes = (bn_bits(&k->n) + 7) / 8;
    if (!k->p.n || !k->q.n || !k->d.n) return 0;
    mont cp;
    if (mont_init(&cp, &k->p)) return -1;
    bn pm1 = k->p, qm1 = k->q;
    pm1.d[0] -= 1; qm1.d[0] -= 1;                /* p, q odd: no borrow */
    if (!k->dp.n) { memset(&k->dp, 0, sizeof k->dp); l_mod(k->dp.d, k->d.d, k->d.n, pm1.d, pm1.n); k->dp.n = pm1.n; }
    if (!k->dq.n) { memset(&k->dq, 0, sizeof k->dq); l_mod(k->dq.d, k->d.d, k->d.n, qm1.d, qm1.n); k->dq.n = qm1.n; }
    if (!k->qinv.n) {                            /* q^(p-2) mod p */
        u64 qm[K], e[K];
        memset(qm, 0, sizeof qm); memset(e, 0, sizeof e);
        l_mod(qm, k->q.d, k->q.n, cp.m, cp.k);
        memcpy(e, k->p.d, (size_t)cp.k * 8);
        u64 two[K];
        memset(two, 0, sizeof two); two[0] = 2;
        l_sub(e, e, two, cp.k);
        memset(&k->qinv, 0, sizeof k->qinv);
        mont_exp(&cp, k->qinv.d, qm, e, cp.k, 0);
        k->qinv.n = cp.k;
    }
    return 0;
}

/* ---- PKCS #1 v1.5 and PSS signatures ---------------------------------------------------------- */
int digest_info(int hash_id, const u8 **prefix, size_t *plen)
{
    static const u8 sha1[] = { 0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14 };
    static const u8 sha256[] = { 0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20 };
    static const u8 sha384[] = { 0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30 };
    static const u8 sha512[] = { 0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40 };
    switch (hash_id) {
    case HASH_SHA1: *prefix = sha1; *plen = sizeof sha1; return 0;
    case HASH_SHA256: *prefix = sha256; *plen = sizeof sha256; return 0;
    case HASH_SHA384: *prefix = sha384; *plen = sizeof sha384; return 0;
    case HASH_SHA512: *prefix = sha512; *plen = sizeof sha512; return 0;
    }
    return -1;
}

static int pkcs1_encode(int bytes, int hash_id, const u8 *hash, u8 *em)
{
    const u8 *pre;
    size_t pl;
    const hash_desc *h = hash_get(hash_id);
    if (!h || digest_info(hash_id, &pre, &pl)) return -1;
    size_t tlen = pl + h->size;
    if ((size_t)bytes < tlen + 11) return -1;
    em[0] = 0; em[1] = 1;
    memset(em + 2, 0xFF, (size_t)bytes - tlen - 3);
    em[bytes - tlen - 1] = 0;
    memcpy(em + bytes - tlen, pre, pl);
    memcpy(em + bytes - h->size, hash, h->size);
    return 0;
}

int rsa_pkcs1_verify(const rsa_key *k, int hash_id, const u8 *hash, const u8 *sig, size_t slen)
{
    u8 m[K * 8], em[K * 8];
    if (slen != (size_t)k->bytes || rsa_public(k, sig, m) || pkcs1_encode(k->bytes, hash_id, hash, em)) return -1;
    return ct_memeq(m, em, (size_t)k->bytes) ? 0 : -1;
}

int rsa_pkcs1_sign(const rsa_key *k, int hash_id, const u8 *hash, u8 *sig)
{
    u8 em[K * 8];
    if (pkcs1_encode(k->bytes, hash_id, hash, em)) return -1;
    return rsa_private(k, em, sig);
}

int rsa_pss_verify(const rsa_key *k, int hash_id, const u8 *hash, const u8 *sig, size_t slen, int salt_len)
{
    const hash_desc *h = hash_get(hash_id);
    u8 m[K * 8];
    if (!h || slen != (size_t)k->bytes || rsa_public(k, sig, m)) return -1;
    int embits = bn_bits(&k->n) - 1, emlen = (embits + 7) / 8, hl = (int)h->size;
    const u8 *em = m + (k->bytes - emlen);
    if (k->bytes > emlen && m[0]) return -1;
    if (salt_len < 0) salt_len = hl;
    if (emlen < hl + salt_len + 2 || em[emlen - 1] != 0xBC) return -1;
    int dblen = emlen - hl - 1;
    u8 db[K * 8];
    memcpy(db, em, (size_t)dblen);
    const u8 *H = em + dblen;
    int unused = 8 * emlen - embits;
    if (db[0] & (u8)(0xFF << (8 - unused))) return -1;
    mgf1_xor(h, H, (size_t)hl, db, (size_t)dblen);
    db[0] &= (u8)(0xFF >> unused);
    for (int i = 0; i < dblen - salt_len - 1; i++) if (db[i]) return -1;
    if (db[dblen - salt_len - 1] != 1) return -1;
    u8 hp[HASH_MAX], zeros[8] = { 0 };
    hash_state s;
    h->init(&s); h->update(&s, zeros, 8); h->update(&s, hash, (size_t)hl); h->update(&s, db + dblen - salt_len, (size_t)salt_len);
    h->final(&s, hp);
    return memcmp(hp, H, (size_t)hl) ? -1 : 0;
}

int rsa_pss_sign(const rsa_key *k, int hash_id, const u8 *hash, u8 *sig)
{
    const hash_desc *h = hash_get(hash_id);
    if (!h) return -1;
    int embits = bn_bits(&k->n) - 1, emlen = (embits + 7) / 8, hl = (int)h->size, sl = hl;
    if (emlen < hl + sl + 2) return -1;
    u8 em[K * 8], salt[HASH_MAX], zeros[8] = { 0 };
    tls_random(salt, (size_t)sl);
    int dblen = emlen - hl - 1;
    u8 *db = em, *H = em + dblen;
    hash_state s;
    h->init(&s); h->update(&s, zeros, 8); h->update(&s, hash, (size_t)hl); h->update(&s, salt, (size_t)sl);
    h->final(&s, H);
    memset(db, 0, (size_t)dblen);
    db[dblen - sl - 1] = 1;
    memcpy(db + dblen - sl, salt, (size_t)sl);
    mgf1_xor(h, H, (size_t)hl, db, (size_t)dblen);
    db[0] &= (u8)(0xFF >> (8 * emlen - embits));
    em[emlen - 1] = 0xBC;
    u8 full[K * 8];
    memset(full, 0, (size_t)k->bytes);
    memcpy(full + k->bytes - emlen, em, (size_t)emlen);
    return rsa_private(k, full, sig);
}
