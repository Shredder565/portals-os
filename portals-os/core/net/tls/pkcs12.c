/*
 * pkcs12.c - PKCS #12 files (RFC 7292). The file is checked with its MAC
 * before anything in it is decrypted; a file without one is refused.
 *
 *   MAC:         HMAC with SHA-1, SHA-256, SHA-384 or SHA-512 (the key from
 *                the PKCS #12 derivation)
 *   encryption:  PBES2 with PBKDF2 (HMAC SHA-1/256/384/512) and AES-CBC:
 *                what OpenSSL 3 and "AES256-SHA256" of Windows write;
 *                pbeWithSHAAnd3-KeyTripleDES-CBC: the older Windows default
 *   not here:    RC2-40 (certificates in very old files), public-key modes,
 *                BER with indefinite lengths (P12_E_UNSUPPORTED or P12_E_BAD)
 */
#include "pkcs12.h"

#ifndef P12_MAX_ITER
#define P12_MAX_ITER 10000000u                   /* a file that asks for more would only keep the computer busy */
#endif

#ifdef P12_TEST
int pkcs12_no_mac_for_tests;                     /* the host test sends damaged files past the MAC */
#endif
static void wipe(void *p, size_t n) { volatile u8 *b = p; while (n--) *b++ = 0; }

/* ---- DES (FIPS 46-3), only to read old files: with tables, so not constant time ---- */
static const u8 IP[64] = { 58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
                           57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7 };
static const u8 PP[32] = { 16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25 };
static const u8 PC1[56] = { 57,49,41,33,25,17,9,1,58,50,42,34,26,18,10,2,59,51,43,35,27,19,11,3,60,52,44,36,
                            63,55,47,39,31,23,15,7,62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,28,20,12,4 };
static const u8 PC2[48] = { 14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
                            41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32 };
static const u8 SB[8][64] = {
    { 14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13 },
    { 15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9 },
    { 10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12 },
    { 7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14 },
    { 2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3 },
    { 12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13 },
    { 4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12 },
    { 13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11 } };
static u64 permute(u64 v, int from, const u8 *t, int n) { u64 r = 0; for (int i = 0; i < n; i++) r = r << 1 | (v >> (from - t[i]) & 1); return r; }
static u64 be64(const u8 *p) { u64 v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }
static void des_keys(const u8 *key, u64 k[16])
{
    u64 cd = permute(be64(key), 64, PC1, 56);
    u32 c = (u32)(cd >> 28), d = (u32)(cd & 0xFFFFFFF);
    for (int i = 0; i < 16; i++) {
        int s = i == 0 || i == 1 || i == 8 || i == 15 ? 1 : 2;
        c = (c << s | c >> (28 - s)) & 0xFFFFFFF; d = (d << s | d >> (28 - s)) & 0xFFFFFFF;
        k[i] = permute((u64)c << 28 | d, 56, PC2, 48);
    }
}
static u64 des_block(u64 v, const u64 k[16], int decrypt)
{
    v = permute(v, 64, IP, 64);
    u32 l = (u32)(v >> 32), r = (u32)v;
    for (int i = 0; i < 16; i++) {
        u64 e = 0;
        for (int j = 0; j < 8; j++) { int t = (4 * j + 31) & 31; e = e << 6 | (t ? r << t | r >> (32 - t) : r) >> 26; }
        e ^= k[decrypt ? 15 - i : i];
        u32 f = 0;
        for (int j = 0; j < 8; j++) { u32 b = (u32)(e >> (42 - 6 * j)) & 0x3F; f = f << 4 | SB[j][(b & 0x20) | (b << 4 & 0x10) | (b >> 1 & 0xF)]; }
        u32 t = r;
        r = l ^ (u32)permute(f, 32, PP, 32);
        l = t;
    }
    u64 x = (u64)r << 32 | l, o = 0;
    for (int i = 0; i < 64; i++) o |= (x >> (63 - i) & 1) << (64 - IP[i]);       /* the inverse of IP */
    return o;
}
static void des3_cbc_decrypt(const u8 key[24], const u8 iv[8], u8 *p, size_t n)
{
    u64 k[3][16], prev = be64(iv);
    for (int i = 0; i < 3; i++) des_keys(key + 8 * i, k[i]);
    for (size_t i = 0; i + 8 <= n; i += 8) {
        u64 c = be64(p + i), v = des_block(des_block(des_block(c, k[2], 1), k[1], 0), k[0], 1) ^ prev;
        for (int j = 0; j < 8; j++) p[i + (size_t)j] = (u8)(v >> (56 - 8 * j));
        prev = c;
    }
    wipe(k, sizeof k);
}

/* ---- keys from passwords ---- */
/* RFC 7292 B.2; pw: the password as big-endian UTF-16 with its NUL (or nothing) */
static int p12_kdf(const hash_desc *h, int id, const u8 *pw, size_t pwn, const u8 *salt, size_t sn, u32 iter, u8 *out, size_t n)
{
    size_t v = h->block, sl = sn ? (sn + v - 1) / v * v : 0, pl = pwn ? (pwn + v - 1) / v * v : 0;
    u8 *i = tls_alloc(sl + pl + 1), d[HASH_BLOCK_MAX], a[HASH_MAX], b[HASH_BLOCK_MAX];
    if (!i) return -1;
    memset(d, id, v);
    for (size_t k = 0; k < sl; k++) i[k] = salt[k % sn];
    for (size_t k = 0; k < pl; k++) i[sl + k] = pw[k % pwn];
    while (n) {
        hash_ctx c;
        hash_init(&c, h); hash_update(&c, d, v); hash_update(&c, i, sl + pl); hash_final(&c, a);
        for (u32 r = 1; r < iter; r++) hash_once(h, a, h->size, a);
        size_t k = n < h->size ? n : h->size;
        memcpy(out, a, k); out += k; n -= k;
        for (size_t j = 0; j < v; j++) b[j] = a[j % h->size];
        for (size_t j = 0; j + v <= sl + pl; j += v) {
            u32 carry = 1;
            for (size_t x = v; x--; ) { carry += (u32)i[j + x] + b[x]; i[j + x] = (u8)carry; carry >>= 8; }
        }
    }
    wipe(i, sl + pl); wipe(a, sizeof a); wipe(b, sizeof b);
    tls_free(i);
    return 0;
}

typedef struct { u8 *be; size_t ben; char *u8s; size_t u8n; } pass_t;

static int der_uint(der_t v, u32 *out)
{
    if (!v.n || v.n > 5 || v.p[0] & 0x80 || (v.n == 5 && v.p[0])) return -1;
    u32 r = 0;
    for (size_t i = 0; i < v.n; i++) r = r << 8 | v.p[i];
    *out = r;
    return 0;
}
static int hash_of_oid(const der_t *o, int hmac_oid)
{
    if (hmac_oid) {
        if (OID_EQ(o, "\x2a\x86\x48\x86\xf7\x0d\x02\x07")) return HASH_SHA1;
        if (OID_EQ(o, "\x2a\x86\x48\x86\xf7\x0d\x02\x09")) return HASH_SHA256;
        if (OID_EQ(o, "\x2a\x86\x48\x86\xf7\x0d\x02\x0a")) return HASH_SHA384;
        if (OID_EQ(o, "\x2a\x86\x48\x86\xf7\x0d\x02\x0b")) return HASH_SHA512;
        return HASH_NONE;
    }
    if (OID_EQ(o, "\x2b\x0e\x03\x02\x1a")) return HASH_SHA1;
    if (OID_EQ(o, "\x60\x86\x48\x01\x65\x03\x04\x02\x01")) return HASH_SHA256;
    if (OID_EQ(o, "\x60\x86\x48\x01\x65\x03\x04\x02\x02")) return HASH_SHA384;
    if (OID_EQ(o, "\x60\x86\x48\x01\x65\x03\x04\x02\x03")) return HASH_SHA512;
    return HASH_NONE;
}

/* decrypts with what the AlgorithmIdentifier (its contents) says; *out is allocated */
static int decrypt(der_t alg, const u8 *in, size_t n, const pass_t *pw, u8 **out, size_t *outn)
{
    der_t oid, par, salt, v;
    u8 key[32], *d;
    if (der_expect(&alg, 0x06, &oid) || der_expect(&alg, 0x30, &par)) return P12_E_BAD;
    u32 iter;
    size_t block;
    *out = NULL;
    if (OID_EQ(&oid, "\x2a\x86\x48\x86\xf7\x0d\x01\x0c\x01\x03")) {               /* pbeWithSHAAnd3-KeyTripleDES-CBC */
        if (der_expect(&par, 0x04, &salt) || der_expect(&par, 0x02, &v) || der_uint(v, &iter)) return P12_E_BAD;
        if (!iter || iter > P12_MAX_ITER || salt.n > 1024) return P12_E_BAD;
        block = 8;
        if (!n || n % block) return P12_E_BAD;
        u8 iv[8];
        const hash_desc *h = hash_get(HASH_SHA1);
        if (!(d = tls_alloc(n))) return P12_E_NOMEM;
        memcpy(d, in, n);
        if (p12_kdf(h, 1, pw->be, pw->ben, salt.p, salt.n, iter, key, 24) || p12_kdf(h, 2, pw->be, pw->ben, salt.p, salt.n, iter, iv, 8)) { tls_free(d); return P12_E_NOMEM; }
        des3_cbc_decrypt(key, iv, d, n);
    } else if (OID_EQ(&oid, "\x2a\x86\x48\x86\xf7\x0d\x01\x05\x0d")) {            /* PBES2 */
        der_t kdf, enc, ko, kp, eo, iv;
        if (der_expect(&par, 0x30, &kdf) || der_expect(&par, 0x30, &enc) || der_expect(&kdf, 0x06, &ko) || der_expect(&enc, 0x06, &eo)) return P12_E_BAD;
        if (!OID_EQ(&ko, "\x2a\x86\x48\x86\xf7\x0d\x01\x05\x0c")) return P12_E_UNSUPPORTED;                      /* PBKDF2 */
        if (der_expect(&kdf, 0x30, &kp) || der_expect(&kp, 0x04, &salt) || der_expect(&kp, 0x02, &v) || der_uint(v, &iter)) return P12_E_BAD;
        if (!iter || iter > P12_MAX_ITER || salt.n > 1024) return P12_E_BAD;
        size_t kn = OID_EQ(&eo, "\x60\x86\x48\x01\x65\x03\x04\x01\x02") ? 16 : OID_EQ(&eo, "\x60\x86\x48\x01\x65\x03\x04\x01\x16") ? 24 :
                    OID_EQ(&eo, "\x60\x86\x48\x01\x65\x03\x04\x01\x2a") ? 32 : 0;
        if (!kn) return P12_E_UNSUPPORTED;
        u32 want = 0;
        if (der_peek(&kp) == 0x02 && (der_expect(&kp, 0x02, &v) || der_uint(v, &want) || want != kn)) return P12_E_BAD;
        int hid = HASH_SHA1;
        if (kp.n) { der_t prf, po; if (der_expect(&kp, 0x30, &prf) || der_expect(&prf, 0x06, &po)) return P12_E_BAD; hid = hash_of_oid(&po, 1); }
        if (hid == HASH_NONE) return P12_E_UNSUPPORTED;
        block = 16;
        if (der_expect(&enc, 0x04, &iv) || iv.n != 16 || !n || n % block) return P12_E_BAD;
        if (!(d = tls_alloc(n))) return P12_E_NOMEM;
        pbkdf2(hash_get(hid), pw->u8s, pw->u8n, salt.p, salt.n, iter, key, kn);
        aes_key ak;
        aes_setkey(&ak, key, kn);
        for (size_t i = 0; i < n; i += 16) {
            aes_decrypt(&ak, in + i, d + i);
            const u8 *prev = i ? in + i - 16 : iv.p;
            for (int j = 0; j < 16; j++) d[i + (size_t)j] ^= prev[j];
        }
        wipe(&ak, sizeof ak);
    } else return P12_E_UNSUPPORTED;
    wipe(key, sizeof key);
    size_t pad = d[n - 1];
    int bad = !pad || pad > block;
    for (size_t i = 0; !bad && i < pad; i++) bad = d[n - 1 - i] != pad;
    if (bad) { wipe(d, n); tls_free(d); return P12_E_PASSWORD; }
    *out = d; *outn = n - pad;
    return 0;
}

static void read_attrs(der_t set, p12_attr *a)
{
    der_t s, oid, vals, v;
    while (!der_expect(&set, 0x30, &s)) {
        if (der_expect(&s, 0x06, &oid) || der_expect(&s, 0x31, &vals)) return;
        if (OID_EQ(&oid, "\x2a\x86\x48\x86\xf7\x0d\x01\x09\x15") && !der_expect(&vals, 0x04, &v)) {
            a->idn = v.n < sizeof a->id ? (int)v.n : (int)sizeof a->id;
            memcpy(a->id, v.p, (size_t)a->idn);
        } else if (OID_EQ(&oid, "\x2a\x86\x48\x86\xf7\x0d\x01\x09\x14") && !der_expect(&vals, 0x1E, &v)) {
            for (a->namen = 0; (size_t)a->namen * 2 + 1 < v.n && a->namen < 99; a->namen++) a->name[a->namen] = (u16)(v.p[2 * a->namen] << 8 | v.p[2 * a->namen + 1]);
        }
    }
}
static int add_key(pkcs12 *o, const u8 *p, size_t n, const p12_attr *a)
{
    if (o->nkeys == P12_MAX_KEYS) return P12_E_UNSUPPORTED;
    u8 *d = tls_alloc(n ? n : 1);
    if (!d) return P12_E_NOMEM;
    memcpy(d, p, n);
    o->keys[o->nkeys].der = d; o->keys[o->nkeys].n = n; o->keys[o->nkeys].a = *a;
    o->nkeys++;
    return 0;
}
static int safe_contents(pkcs12 *o, const u8 *p, size_t n, const pass_t *pw, int depth)
{
    der_t in = { p, n }, seq, bag;
    if (depth > 4 || der_expect(&in, 0x30, &seq)) return P12_E_BAD;
    while (seq.n) {
        der_t oid, val, set, body;
        p12_attr a;
        memset(&a, 0, sizeof a);
        if (der_expect(&seq, 0x30, &bag) || der_expect(&bag, 0x06, &oid) || der_expect(&bag, 0xA0, &val)) return P12_E_BAD;
        if (bag.n && !der_expect(&bag, 0x31, &set)) read_attrs(set, &a);
        int r = 0;
        if (oid.n != 11 || memcmp(oid.p, "\x2a\x86\x48\x86\xf7\x0d\x01\x0c\x0a\x01", 10)) continue;
        switch (oid.p[10]) {
        case 1: r = add_key(o, val.p, val.n, &a); break;                       /* KeyBag */
        case 2: {                                                              /* PKCS8ShroudedKeyBag */
            der_t alg, data;
            u8 *d;
            size_t dn;
            if (der_expect(&val, 0x30, &body) || der_expect(&body, 0x30, &alg) || der_expect(&body, 0x04, &data)) return P12_E_BAD;
            if (!(r = decrypt(alg, data.p, data.n, pw, &d, &dn))) { r = add_key(o, d, dn, &a); wipe(d, dn); tls_free(d); }
            break;
        }
        case 3: {                                                              /* CertBag */
            der_t co, cv, cert;
            if (der_expect(&val, 0x30, &body) || der_expect(&body, 0x06, &co) || der_expect(&body, 0xA0, &cv) || der_expect(&cv, 0x04, &cert)) return P12_E_BAD;
            if (!OID_EQ(&co, "\x2a\x86\x48\x86\xf7\x0d\x01\x09\x16\x01")) break;
            if (o->ncerts == P12_MAX_CERTS) return P12_E_UNSUPPORTED;
            x509 *x = x509_new(cert.p, cert.n);
            if (!x) return P12_E_BAD;
            o->certs[o->ncerts].x = x; o->certs[o->ncerts].a = a;
            o->ncerts++;
            break;
        }
        case 6: r = safe_contents(o, val.p, val.n, pw, depth + 1); break;       /* SafeContents in SafeContents */
        }
        if (r) return r;
    }
    return 0;
}

static int check_mac(der_t mac, der_t data, pass_t *pw)
{
    der_t di, alg, oid, dig, salt, v;
    u32 iter = 1;
    if (der_expect(&mac, 0x30, &di) || der_expect(&di, 0x30, &alg) || der_expect(&alg, 0x06, &oid) || der_expect(&di, 0x04, &dig) || der_expect(&mac, 0x04, &salt)) return P12_E_BAD;
    if (mac.n && (der_expect(&mac, 0x02, &v) || der_uint(v, &iter))) return P12_E_BAD;
    if (!iter || iter > P12_MAX_ITER || salt.n > 1024) return P12_E_BAD;
    int id = hash_of_oid(&oid, 0);
    if (id == HASH_NONE) return P12_E_UNSUPPORTED;                              /* (PBMAC1 of RFC 9579) */
    const hash_desc *h = hash_get(id);
    if (dig.n != h->size) return P12_E_BAD;
    for (int round = 0; round < 2; round++) {
        u8 key[HASH_MAX], m[HASH_MAX];
        if (p12_kdf(h, 3, pw->be, pw->ben, salt.p, salt.n, iter, key, h->size)) return P12_E_NOMEM;
        hmac(h, key, h->size, data.p, data.n, m);
        if (!memcmp(m, dig.p, h->size)) return 0;
        if (pw->ben != 2) break;
        pw->ben = 0;                                                           /* no password: written with and without the NUL */
    }
#ifdef P12_TEST
    if (pkcs12_no_mac_for_tests) return 0;
#endif
    return P12_E_PASSWORD;
}

#define OID_DATA "\x2a\x86\x48\x86\xf7\x0d\x01\x07\x01"
#define OID_ENCRYPTED "\x2a\x86\x48\x86\xf7\x0d\x01\x07\x06"
static int parse(pkcs12 *o, const u8 *der, size_t len, pass_t *pw)
{
    der_t in = { der, len }, pfx, ver, ci, oid, c0, safe, mac, list;
    if (der_expect(&in, 0x30, &pfx) || der_expect(&pfx, 0x02, &ver) || ver.n != 1 || ver.p[0] != 3 || der_expect(&pfx, 0x30, &ci)) return P12_E_BAD;
    if (der_expect(&ci, 0x06, &oid)) return P12_E_BAD;
    if (!OID_EQ(&oid, OID_DATA)) return P12_E_UNSUPPORTED;                       /* (signed instead of a MAC) */
    if (der_expect(&ci, 0xA0, &c0) || der_expect(&c0, 0x04, &safe) || der_expect(&pfx, 0x30, &mac)) return P12_E_BAD;
    int r = check_mac(mac, safe, pw);
    if (r) return r;
    if (der_expect(&safe, 0x30, &list)) return P12_E_BAD;
    while (list.n) {
        der_t e, body;
        if (der_expect(&list, 0x30, &e) || der_expect(&e, 0x06, &oid) || der_expect(&e, 0xA0, &c0)) return P12_E_BAD;
        if (OID_EQ(&oid, OID_DATA)) {
            if (der_expect(&c0, 0x04, &body)) return P12_E_BAD;
            r = safe_contents(o, body.p, body.n, pw, 0);
        } else if (OID_EQ(&oid, OID_ENCRYPTED)) {
            der_t ed, v, eci, alg, data;
            u8 *d;
            size_t dn;
            if (der_expect(&c0, 0x30, &ed) || der_expect(&ed, 0x02, &v) || der_expect(&ed, 0x30, &eci) || der_expect(&eci, 0x06, &oid) ||
                der_expect(&eci, 0x30, &alg) || der_expect(&eci, 0x80, &data)) return P12_E_BAD;
            if (!(r = decrypt(alg, data.p, data.n, pw, &d, &dn))) { r = safe_contents(o, d, dn, pw, 0); wipe(d, dn); tls_free(d); }
        } else r = P12_E_UNSUPPORTED;
        if (r) return r;
    }
    return 0;
}

int pkcs12_parse(pkcs12 *o, const u8 *der, size_t len, const u16 *pw, size_t pwn)
{
    memset(o, 0, sizeof *o);
    pass_t p = { tls_alloc(pwn * 2 + 2), pwn * 2 + 2, tls_alloc(pwn * 3 + 1), 0 };
    int r = P12_E_NOMEM;
    if (p.be && p.u8s) {
        for (size_t i = 0; i <= pwn; i++) { u16 c = i < pwn ? pw[i] : 0; p.be[2 * i] = (u8)(c >> 8); p.be[2 * i + 1] = (u8)c; }
        for (size_t i = 0; i < pwn; i++) {
            u32 c = pw[i];
            if ((c & 0xFC00) == 0xD800 && i + 1 < pwn && (pw[i + 1] & 0xFC00) == 0xDC00) c = 0x10000 + ((c & 0x3FF) << 10 | (pw[++i] & 0x3FF));
            u8 *q = (u8 *)p.u8s + p.u8n;
            if (c < 0x80) { q[0] = (u8)c; p.u8n++; }
            else if (c < 0x800) { q[0] = (u8)(0xC0 | c >> 6); q[1] = (u8)(0x80 | (c & 63)); p.u8n += 2; }
            else if (c < 0x10000) { q[0] = (u8)(0xE0 | c >> 12); q[1] = (u8)(0x80 | (c >> 6 & 63)); q[2] = (u8)(0x80 | (c & 63)); p.u8n += 3; }
            else { q[0] = (u8)(0xF0 | c >> 18); q[1] = (u8)(0x80 | (c >> 12 & 63)); q[2] = (u8)(0x80 | (c >> 6 & 63)); q[3] = (u8)(0x80 | (c & 63)); p.u8n += 4; }
        }
        r = parse(o, der, len, &p);
    }
    if (p.be) wipe(p.be, pwn * 2 + 2);
    if (p.u8s) wipe(p.u8s, pwn * 3 + 1);
    tls_free(p.be); tls_free(p.u8s);
    if (r) pkcs12_free(o);
    return r;
}

void pkcs12_free(pkcs12 *o)
{
    for (int i = 0; i < o->nkeys; i++) { wipe(o->keys[i].der, o->keys[i].n); tls_free(o->keys[i].der); }
    for (int i = 0; i < o->ncerts; i++) x509_delete(o->certs[i].x);
    memset(o, 0, sizeof *o);
}

int privkey_matches(const tls_privkey *k, const x509 *c)
{
    if (k->type != c->key_type) return 0;
    if (k->type == KEY_EC) return k->curve == c->curve && c->key.n == (size_t)(1 + 2 * ec_size(k->curve)) && !memcmp(c->key.p, k->ec_pub, c->key.n);
    rsa_key r;
    return k->rsa && !x509_get_rsa(c, &r) && !bn_cmp(&r.n, &k->rsa->n);
}
