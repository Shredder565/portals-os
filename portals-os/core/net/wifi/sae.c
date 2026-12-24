/*
 * sae.c - WPA3-Personal: Simultaneous Authentication of Equals (the
 * "dragonfly" key exchange, IEEE 802.11-2020 12.4) on NIST P-256 (group 19).
 *
 * Password element: hunting-and-pecking (12.4.4.2.2, always the full 40
 * rounds) and hash-to-element (12.4.4.2.3: HKDF + simplified SWU, RFC 9380
 * style; preferred when the AP supports it). The arithmetic is the P-256
 * code of core/net/tls/ec.c, which this file includes to reach its field and
 * point functions.
 *
 * Side channels: the secret scalar multiplications use ec.c's fixed-window
 * code. Hunting-and-pecking runs a fixed number of rounds with the same work
 * in each, but its square-root test is a plain exponentiation - against a
 * local attacker with a cache side channel only H2E should be trusted.
 * Not here: other groups, password identifiers, SAE-PK, the rejected-groups
 * element.
 */
#include "ieee80211.h"
#include "../tls/ec.c"

const u8 *sae_test_rand, *sae_test_mask;

static void fe_small(const mfield *f, u64 *r, u64 v) { u64 t[ECL] = { v }; mf_to(f, r, t); }
static void fe_neg(const mfield *f, u64 *r, const u64 *a) { u64 z[ECL] = { 0 }; mf_sub(f, r, z, a); }
static int  fe_eq(const mfield *f, const u64 *a, const u64 *b) { return cmp_n(a, b, f->n) == 0; }
static void fe_rhs(const curve *c, u64 *r, const u64 *x)            /* x^3 - 3x + b */
{
    const mfield *f = &c->fp;
    u64 t[ECL], x3[ECL];
    mf_mul(f, x3, x, x); mf_mul(f, x3, x3, x);
    mf_add(f, t, x, x); mf_add(f, t, t, x);
    mf_sub(f, x3, x3, t); mf_add(f, r, x3, c->b);
}
static int fe_is_square(const mfield *f, const u64 *v)              /* Euler: v^((p-1)/2) is 1 (or v is 0) */
{
    u64 e[ECL] = { 0 }, r[ECL];
    for (int i = 0; i < f->n; i++) e[i] = f->p[i] >> 1 | (i + 1 < f->n ? f->p[i + 1] << 63 : 0);
    mf_pow(f, r, v, e);
    return fe_eq(f, r, f->one) || is_zero_n(v, f->n);
}
static void fe_sqrt(const mfield *f, u64 *r, const u64 *v)          /* p = 3 mod 4: v^((p+1)/4) */
{
    u64 e[ECL] = { 0 }, one[ECL] = { 1 };
    add_n(e, f->p, one, f->n);                                      /* no carry for P-256 (p + 1 < 2^256) */
    for (int i = 0; i < f->n; i++) e[i] = e[i] >> 2 | (i + 1 < f->n ? e[i + 1] << 62 : 0);
    mf_pow(f, r, v, e);
}
static int fe_lsb(const mfield *f, const u64 *mont) { u64 t[ECL]; mf_from(f, t, mont); return (int)(t[0] & 1); }

/* big-endian bytes (up to 48) mod p, into Montgomery form */
static void fe_from_wide(const mfield *f, u64 *r, const u8 *v, int len)
{
    u64 hi[ECL] = { 0 }, lo[ECL] = { 0 }, t[ECL];
    int b = f->n * 8;
    if (len > b) from_be(hi, f->n, v, len - b);
    from_be(lo, f->n, v + (len > b ? len - b : 0), len > b ? b : len);
    u64 borrow = sub_n(t, lo, f->p, f->n);
    if (!borrow) memcpy(lo, t, sizeof t);                           /* lo < 2p */
    mf_to(f, hi, hi);                                               /* as an integer: hi * 2^(64n) mod p */
    mf_add(f, t, hi, lo);
    mf_to(f, r, t);
}

static void max_min(const u8 *a1, const u8 *a2, u8 out[12])
{
    int a = memcmp(a1, a2, 6) > 0;
    memcpy(out, a ? a1 : a2, 6); memcpy(out + 6, a ? a2 : a1, 6);
}

static void point_out(const curve *c, const u64 *xm, const u64 *ym, u8 out[65])
{
    u64 x[ECL], y[ECL];
    mf_from(&c->fp, x, xm); mf_from(&c->fp, y, ym);
    pt_encode(c, x, y, out);
}

/* ---- hunting and pecking ----------------------------------------------------- */
int sae_derive_pwe_hnp(const u8 *a1, const u8 *a2, const char *password, u8 pwe[65])
{
    const curve *c = get_curve(EC_P256);
    const mfield *f = &c->fp;
    u8 addrs[12], seed[32], val[32], pbe[32], save_seed[32] = { 0 };
    u64 x[ECL], xm[ECL], y2[ECL], sx[ECL] = { 0 };
    int found = 0;
    max_min(a1, a2, addrs);
    to_be(pbe, 32, f->p);
    for (int counter = 1; counter <= 40; counter++) {
        hmac_ctx h;
        u8 ctr = (u8)counter;
        hmac_init(&h, hash_get(HASH_SHA256), addrs, 12);
        hmac_update(&h, password, strlen(password));
        hmac_update(&h, &ctr, 1);
        hmac_final(&h, seed);
        wpa_kdf_sha256(seed, 32, "SAE Hunting and Pecking", pbe, 32, val, 32);
        memset(x, 0, sizeof x);
        from_be(x, f->n, val, 32);
        int ok = cmp_n(x, f->p, f->n) < 0;
        mf_to(f, xm, x);
        fe_rhs(c, y2, xm);
        ok &= fe_is_square(f, y2);
        if (ok && !found) { memcpy(sx, xm, sizeof sx); memcpy(save_seed, seed, 32); found = 1; }
    }
    if (!found) return -1;
    u64 y[ECL], ny[ECL];
    fe_rhs(c, y2, sx);
    fe_sqrt(f, y, y2);
    if (fe_lsb(f, y) != (save_seed[31] & 1)) { fe_neg(f, ny, y); memcpy(y, ny, sizeof y); }
    point_out(c, sx, y, pwe);
    tls_wipe(seed, sizeof seed); tls_wipe(save_seed, sizeof save_seed);
    return 0;
}

/* ---- hash to element ------------------------------------------------------------ */
static void sswu(const curve *c, const u64 *u, jpoint *out)       /* u in Montgomery form */
{
    const mfield *f = &c->fp;
    u64 z[ECL], a[ECL], u2[ECL], zu2[ECL], m[ECL], t[ECL], x1[ECL], x2[ECL], gx1[ECL], gx2[ECL], tmp[ECL], y[ECL], ny[ECL];
    fe_small(f, tmp, 10); fe_neg(f, z, tmp);                        /* z = -10 */
    fe_small(f, tmp, 3); fe_neg(f, a, tmp);                         /* a = -3 */
    mf_mul(f, u2, u, u);
    mf_mul(f, zu2, z, u2);
    mf_mul(f, m, zu2, zu2); mf_add(f, m, m, zu2);                   /* z^2 u^4 + z u^2 */
    int mzero = is_zero_n(m, f->n);
    mf_inv(f, t, m);
    u64 nb_a[ECL], ai[ECL];
    mf_inv(f, ai, a);
    mf_mul(f, nb_a, c->b, ai); fe_neg(f, nb_a, nb_a);               /* -b/a */
    if (mzero) {                                                    /* b / (z a) */
        mf_mul(f, tmp, z, a); mf_inv(f, tmp, tmp); mf_mul(f, x1, c->b, tmp);
    } else {
        mf_add(f, tmp, f->one, t); mf_mul(f, x1, nb_a, tmp);        /* (-b/a)(1 + t) */
    }
    fe_rhs(c, gx1, x1);
    mf_mul(f, x2, zu2, x1);
    fe_rhs(c, gx2, x2);
    int l = fe_is_square(f, gx1);
    const u64 *v = l ? gx1 : gx2, *x = l ? x1 : x2;
    fe_sqrt(f, y, v);
    if (fe_lsb(f, u) != fe_lsb(f, y)) { fe_neg(f, ny, y); memcpy(y, ny, sizeof y); }
    memset(out, 0, sizeof *out);
    memcpy(out->x, x, sizeof(u64) * ECL); memcpy(out->y, y, sizeof y); memcpy(out->z, f->one, sizeof out->z);
}

int sae_derive_pt_h2e(const u8 *ssid, int ssid_len, const char *password, const char *identifier, u8 pt[65])
{
    const curve *c = get_curve(EC_P256);
    const mfield *f = &c->fp;
    const hash_desc *h = hash_get(HASH_SHA256);
    u8 seed[32], val[48], ikm[128];
    size_t pl = strlen(password), il = identifier ? strlen(identifier) : 0;
    if (pl + il > sizeof ikm) return -1;
    memcpy(ikm, password, pl);
    if (il) memcpy(ikm + pl, identifier, il);
    hkdf_extract(h, ssid, (size_t)ssid_len, ikm, pl + il, seed);
    u64 u[ECL];
    jpoint p1, p2, sum;
    hkdf_expand(h, seed, "SAE Hash to Element u1 P1", 25, val, 48);
    fe_from_wide(f, u, val, 48); sswu(c, u, &p1);
    hkdf_expand(h, seed, "SAE Hash to Element u2 P2", 25, val, 48);
    fe_from_wide(f, u, val, 48); sswu(c, u, &p2);
    pt_add_vt(c, &sum, &p1, &p2);
    u64 x[ECL], y[ECL];
    if (pt_affine(c, &sum, x, y) < 0) return -1;
    pt_encode(c, x, y, pt);
    tls_wipe(seed, sizeof seed); tls_wipe(ikm, sizeof ikm);
    return 0;
}

int sae_derive_pwe_h2e(const u8 pt[65], const u8 *a1, const u8 *a2, u8 pwe[65])
{
    const curve *c = get_curve(EC_P256);
    const mfield *fn = &c->fn;
    u8 addrs[12], zero[32] = { 0 }, hv[32], vb[32];
    u64 v[ECL] = { 0 }, rm1[ECL], t[ECL], one[ECL] = { 1 };
    max_min(a1, a2, addrs);
    hmac(hash_get(HASH_SHA256), zero, 32, addrs, 12, hv);
    from_be(v, fn->n, hv, 32);
    sub_n(rm1, fn->p, one, fn->n);
    if (!sub_n(t, v, rm1, fn->n)) memcpy(v, t, sizeof t);           /* v mod (r - 1) */
    add_n(v, v, one, fn->n);                                        /* + 1 */
    to_be(vb, 32, v);
    jpoint p, q;
    if (pt_decode(c, &p, pt, 65) < 0) return -1;
    pt_mul(c, &q, vb, &p);
    u64 x[ECL], y[ECL];
    if (pt_affine(c, &q, x, y) < 0) return -1;
    pt_encode(c, x, y, pwe);
    return 0;
}

/* ---- the exchange ------------------------------------------------------------------ */
static void rand_scalar(const curve *c, u8 out[32])
{
    u64 v[ECL], two[ECL] = { 2 };
    do {
        wifi_random(out, 32);
        memset(v, 0, sizeof v);
        from_be(v, c->fn.n, out, 32);
    } while (cmp_n(v, c->fn.p, c->fn.n) >= 0 || cmp_n(v, two, c->fn.n) < 0);
}

int sae_init(sae_ctx *s, const u8 *own, const u8 *peer, const char *password, const u8 *ssid, int ssid_len, int h2e)
{
    memset(s, 0, sizeof *s);
    s->group = 19; s->h2e = h2e;
    memcpy(s->own, own, 6); memcpy(s->peer, peer, 6);
    if (strlen(password) >= sizeof s->password) return -1;
    strcpy(s->password, password);
    if (h2e) {
        u8 pt[65];
        if (sae_derive_pt_h2e(ssid, ssid_len, password, NULL, pt) < 0 || sae_derive_pwe_h2e(pt, own, peer, s->pwe) < 0) return -1;
    } else if (sae_derive_pwe_hnp(own, peer, password, s->pwe) < 0) return -1;

    const curve *c = get_curve(EC_P256);
    const mfield *fn = &c->fn;
    u64 r[ECL] = { 0 }, m[ECL] = { 0 }, sc[ECL], one[ECL] = { 1 };
    for (;;) {
        if (sae_test_rand) memcpy(s->rand, sae_test_rand, 32); else rand_scalar(c, s->rand);
        if (sae_test_mask) memcpy(s->mask, sae_test_mask, 32); else rand_scalar(c, s->mask);
        from_be(r, fn->n, s->rand, 32); from_be(m, fn->n, s->mask, 32);
        mf_add(fn, sc, r, m);                                       /* (rand + mask) mod r */
        if (cmp_n(sc, one, fn->n) > 0 || sae_test_rand) break;
    }
    to_be(s->own_scalar, 32, sc);
    jpoint pwe, e;
    if (pt_decode(c, &pwe, s->pwe, 65) < 0) return -1;
    pt_mul(c, &e, s->mask, &pwe);
    u64 x[ECL], y[ECL], ny[ECL];
    if (pt_affine(c, &e, x, y) < 0) return -1;
    sub_n(ny, c->fp.p, y, c->fp.n);                                 /* the inverse element: (x, p - y) */
    to_be(s->own_elem, 32, x); to_be(s->own_elem + 32, 32, ny);
    return 0;
}

int sae_build_commit(sae_ctx *s, u8 *o)
{
    int n = 0;
    wle16(o, (u16)s->group); n = 2;
    if (s->token_len && !s->h2e) { memcpy(o + n, s->token, (size_t)s->token_len); n += s->token_len; }
    memcpy(o + n, s->own_scalar, 32); n += 32;
    memcpy(o + n, s->own_elem, 64); n += 64;
    if (s->token_len && s->h2e) {                                   /* anti-clogging token container element */
        o[n++] = IE_EXT; o[n++] = (u8)(1 + s->token_len); o[n++] = 93;
        memcpy(o + n, s->token, (size_t)s->token_len); n += s->token_len;
    }
    return n;
}

int sae_rx_commit(sae_ctx *s, const u8 *b, int len)
{
    const curve *c = get_curve(EC_P256);
    const mfield *fn = &c->fn;
    if (len < 2 + 96 || le16(b) != s->group) return -1;
    const u8 *ps = b + 2, *pe = b + 34;
    u64 v[ECL] = { 0 }, one[ECL] = { 1 };
    from_be(v, fn->n, ps, 32);
    if (cmp_n(v, one, fn->n) <= 0 || cmp_n(v, fn->p, fn->n) >= 0) return -1;      /* 1 < scalar < r */
    if (!memcmp(ps, s->own_scalar, 32) && !memcmp(pe, s->own_elem, 64)) return -1; /* our own commit reflected */
    u8 pub[65];
    pub[0] = 4; memcpy(pub + 1, pe, 64);
    jpoint elem, pwe, t, k;
    if (pt_decode(c, &elem, pub, 65) < 0) return -1;                               /* not on the curve */
    if (pt_decode(c, &pwe, s->pwe, 65) < 0) return -1;
    memcpy(s->peer_scalar, ps, 32); memcpy(s->peer_elem, pe, 64);
    pt_mul(c, &t, ps, &pwe);                                        /* public values */
    pt_add_vt(c, &t, &t, &elem);
    pt_mul(c, &k, s->rand, &t);
    u64 kx[ECL];
    if (pt_affine(c, &k, kx, NULL) < 0) return -1;                  /* the point at infinity */
    u8 kb[32], zero[32] = { 0 }, keyseed[32], sum[32], out[64];
    to_be(kb, 32, kx);
    hmac(hash_get(HASH_SHA256), zero, 32, kb, 32, keyseed);
    u64 a[ECL] = { 0 }, bb[ECL] = { 0 }, sm[ECL];
    from_be(a, fn->n, s->own_scalar, 32); from_be(bb, fn->n, ps, 32);
    mf_add(fn, sm, a, bb);
    to_be(sum, 32, sm);
    wpa_kdf_sha256(keyseed, 32, "SAE KCK and PMK", sum, 32, out, 64);
    memcpy(s->kck, out, 32); memcpy(s->pmk, out + 32, 32);
    memcpy(s->pmkid, sum, 16);
    tls_wipe(kb, sizeof kb); tls_wipe(keyseed, sizeof keyseed); tls_wipe(out, sizeof out);
    s->state = 1;
    return 0;
}

static void confirm_value(sae_ctx *s, u16 sc, int ours, u8 out[32])
{
    hmac_ctx h;
    u8 c[2];
    wle16(c, sc);
    hmac_init(&h, hash_get(HASH_SHA256), s->kck, 32);
    hmac_update(&h, c, 2);
    hmac_update(&h, ours ? s->own_scalar : s->peer_scalar, 32);
    hmac_update(&h, ours ? s->own_elem : s->peer_elem, 64);
    hmac_update(&h, ours ? s->peer_scalar : s->own_scalar, 32);
    hmac_update(&h, ours ? s->peer_elem : s->own_elem, 64);
    hmac_final(&h, out);
}

int sae_build_confirm(sae_ctx *s, u8 *o)
{
    if (!s->send_confirm) s->send_confirm = 1;
    wle16(o, s->send_confirm);
    confirm_value(s, s->send_confirm, 1, o + 2);
    return 34;
}

int sae_rx_confirm(sae_ctx *s, const u8 *b, int len)
{
    u8 v[32];
    if (len < 34 || s->state < 1) return -1;
    confirm_value(s, le16(b), 0, v);
    if (!ct_memeq(v, b + 2, 32)) return -1;
    s->state = 2;
    return 0;
}
