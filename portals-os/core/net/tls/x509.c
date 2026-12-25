/*
 * x509.c - DER, X.509 certificates, PEM, private keys, the certificate
 * store and path validation (see x509.h). Strict DER: definite lengths,
 * minimal length encodings; anything malformed is refused.
 */
#include "x509.h"

/* ---- DER ------------------------------------------------------------------------- */
int der_read(der_t *d, u8 *tag, der_t *val, der_t *whole)
{
    if (d->n < 2) return -1;
    const u8 *start = d->p;
    u8 t = d->p[0];
    if ((t & 0x1F) == 0x1F) return -1;           /* high tag numbers: not used in what we parse */
    size_t len = d->p[1], hl = 2;
    if (len & 0x80) {
        int nb = (int)(len & 0x7F);
        if (nb < 1 || nb > 4 || d->n < 2 + (size_t)nb) return -1;
        len = 0;
        for (int i = 0; i < nb; i++) len = (len << 8) | d->p[2 + i];
        if (len < 128 || (nb > 1 && !d->p[2])) return -1;   /* not minimal */
        hl += (size_t)nb;
    }
    if (len > d->n - hl) return -1;
    if (tag) *tag = t;
    if (val) { val->p = d->p + hl; val->n = len; }
    if (whole) { whole->p = start; whole->n = hl + len; }
    d->p += hl + len; d->n -= hl + len;
    return 0;
}

int der_expect(der_t *d, u8 tag, der_t *val)
{
    der_t save = *d;
    u8 t;
    if (der_read(d, &t, val, NULL) || t != tag) { *d = save; return -1; }
    return 0;
}

int der_peek(const der_t *d) { return d->n ? d->p[0] : -1; }
int der_oid_eq(const der_t *oid, const u8 *bytes, size_t n) { return oid->n == n && !memcmp(oid->p, bytes, n); }

/* ---- OIDs (contents bytes) ------------------------------------------------------------ */
#define O_RSA          "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01"
#define O_RSA_SHA1     "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x05"
#define O_RSA_SHA256   "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0b"
#define O_RSA_SHA384   "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0c"
#define O_RSA_SHA512   "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0d"
#define O_RSA_PSS      "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0a"
#define O_MGF1         "\x2a\x86\x48\x86\xf7\x0d\x01\x01\x08"
#define O_ECDSA_SHA1   "\x2a\x86\x48\xce\x3d\x04\x01"
#define O_ECDSA_SHA256 "\x2a\x86\x48\xce\x3d\x04\x03\x02"
#define O_ECDSA_SHA384 "\x2a\x86\x48\xce\x3d\x04\x03\x03"
#define O_ECDSA_SHA512 "\x2a\x86\x48\xce\x3d\x04\x03\x04"
#define O_EC_PUBKEY    "\x2a\x86\x48\xce\x3d\x02\x01"
#define O_P256         "\x2a\x86\x48\xce\x3d\x03\x01\x07"
#define O_P384         "\x2b\x81\x04\x00\x22"
#define O_SHA1         "\x2b\x0e\x03\x02\x1a"
#define O_SHA256       "\x60\x86\x48\x01\x65\x03\x04\x02\x01"
#define O_SHA384       "\x60\x86\x48\x01\x65\x03\x04\x02\x02"
#define O_SHA512       "\x60\x86\x48\x01\x65\x03\x04\x02\x03"
#define O_EXT(n)       "\x55\x1d" n
#define O_EKU_SERVER   "\x2b\x06\x01\x05\x05\x07\x03\x01"
#define O_EKU_CLIENT   "\x2b\x06\x01\x05\x05\x07\x03\x02"
#define O_EKU_ANY      "\x55\x1d\x25\x00"
#define O_CN           "\x55\x04\x03"

static int hash_oid(const der_t *o)
{
    if (OID_EQ(o, O_SHA1)) return HASH_SHA1;
    if (OID_EQ(o, O_SHA256)) return HASH_SHA256;
    if (OID_EQ(o, O_SHA384)) return HASH_SHA384;
    if (OID_EQ(o, O_SHA512)) return HASH_SHA512;
    return HASH_NONE;
}

/* AlgorithmIdentifier of a signature -> alg, hash, PSS salt */
int x509_parse_sig_alg(der_t alg, int *sa, int *sh, int *salt)
{
    der_t oid;
    if (der_expect(&alg, 0x06, &oid)) return -1;
    *salt = -1;
    if (OID_EQ(&oid, O_RSA_SHA256)) { *sa = SIGALG_RSA_PKCS1; *sh = HASH_SHA256; }
    else if (OID_EQ(&oid, O_RSA_SHA384)) { *sa = SIGALG_RSA_PKCS1; *sh = HASH_SHA384; }
    else if (OID_EQ(&oid, O_RSA_SHA512)) { *sa = SIGALG_RSA_PKCS1; *sh = HASH_SHA512; }
    else if (OID_EQ(&oid, O_RSA_SHA1)) { *sa = SIGALG_RSA_PKCS1; *sh = HASH_SHA1; }
    else if (OID_EQ(&oid, O_ECDSA_SHA256)) { *sa = SIGALG_ECDSA; *sh = HASH_SHA256; }
    else if (OID_EQ(&oid, O_ECDSA_SHA384)) { *sa = SIGALG_ECDSA; *sh = HASH_SHA384; }
    else if (OID_EQ(&oid, O_ECDSA_SHA512)) { *sa = SIGALG_ECDSA; *sh = HASH_SHA512; }
    else if (OID_EQ(&oid, O_ECDSA_SHA1)) { *sa = SIGALG_ECDSA; *sh = HASH_SHA1; }
    else if (OID_EQ(&oid, O_RSA_PSS)) {
        /* RSASSA-PSS-params: [0] hash, [1] MGF1(hash), [2] salt length (defaults SHA-1, 20) */
        der_t params, x;
        *sa = SIGALG_RSA_PSS; *sh = HASH_SHA1; *salt = 20;
        if (der_expect(&alg, 0x30, &params)) return -1;
        if (!der_expect(&params, 0xA0, &x)) {
            der_t ai, ho;
            if (der_expect(&x, 0x30, &ai) || der_expect(&ai, 0x06, &ho) || !(*sh = hash_oid(&ho))) return -1;
        }
        if (!der_expect(&params, 0xA1, &x)) {          /* MGF1 with the same hash only */
            der_t ai, mo, hai, ho;
            if (der_expect(&x, 0x30, &ai) || der_expect(&ai, 0x06, &mo) || !OID_EQ(&mo, O_MGF1) ||
                der_expect(&ai, 0x30, &hai) || der_expect(&hai, 0x06, &ho) || hash_oid(&ho) != *sh) return -1;
        }
        if (!der_expect(&params, 0xA2, &x)) {
            der_t v;
            if (der_expect(&x, 0x02, &v) || v.n > 2) return -1;
            *salt = 0;
            for (size_t i = 0; i < v.n; i++) *salt = (*salt << 8) | v.p[i];
        }
        return 0;
    } else return -1;
    return 0;
}

/* UTCTime / GeneralizedTime -> seconds since 1970 */
static s64 days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    s64 era = (y >= 0 ? y : y - 399) / 400;
    int yoe = (int)(y - era * 400);
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
int x509_parse_time(u8 tag, der_t v, s64 *out)
{
    int dig[14], n = (int)v.n, yl = tag == 0x17 ? 2 : tag == 0x18 ? 4 : 0;
    if (!yl || n != yl + 11 || v.p[n - 1] != 'Z') return -1;
    for (int i = 0; i < n - 1; i++) { if (v.p[i] < '0' || v.p[i] > '9') return -1; dig[i] = v.p[i] - '0'; }
    int y = yl == 2 ? dig[0] * 10 + dig[1] : dig[0] * 1000 + dig[1] * 100 + dig[2] * 10 + dig[3];
    if (yl == 2) y += y >= 50 ? 1900 : 2000;
    const int *t = dig + yl;
    int mo = t[0] * 10 + t[1], d = t[2] * 10 + t[3], h = t[4] * 10 + t[5], mi = t[6] * 10 + t[7], s = t[8] * 10 + t[9];
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 60) return -1;
    *out = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
    return 0;
}

int x509_time_string(s64 t, char *out)
{
    s64 days = t >= 0 ? t / 86400 : (t - 86399) / 86400, secs = t - days * 86400;
    s64 z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    int doe = (int)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = (int)(yoe + era * 400), doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    int n = 0;
    const char *fmt = "dddd-dd-dd dd:dd:dd UTC";
    int vals[6] = { y, m, d, (int)(secs / 3600), (int)(secs / 60 % 60), (int)(secs % 60) }, widths[6] = { 4, 2, 2, 2, 2, 2 }, vi = 0;
    for (const char *f = fmt; *f; ) {
        if (*f == 'd') {
            int w = widths[vi], v = vals[vi++];
            for (int i = w - 1; i >= 0; i--) { out[n + i] = (char)('0' + v % 10); v /= 10; }
            n += w; f += w;
        } else out[n++] = *f++;
    }
    out[n] = 0;
    return n;
}

static int parse_spki(x509 *c, der_t spki)
{
    der_t alg, oid, bits;
    if (der_expect(&spki, 0x30, &alg) || der_expect(&alg, 0x06, &oid) || der_expect(&spki, 0x03, &bits) || bits.n < 1 || bits.p[0]) return -1;
    bits.p++; bits.n--;
    c->key = bits;
    if (OID_EQ(&oid, O_RSA)) {
        der_t seq, n, e;
        der_t b = bits;
        if (der_expect(&b, 0x30, &seq) || der_expect(&seq, 0x02, &n) || der_expect(&seq, 0x02, &e) || !n.n || !e.n) return -1;
        while (n.n > 1 && !n.p[0]) { n.p++; n.n--; }
        c->key_type = KEY_RSA; c->rsa_n = n; c->rsa_e = e;
        c->key_bits = (int)n.n * 8;
        for (u8 t = n.p[0]; t < 0x80 && c->key_bits > 0; t = (u8)(t << 1)) c->key_bits--;
        return 0;
    }
    if (OID_EQ(&oid, O_EC_PUBKEY)) {
        der_t curve;
        if (der_expect(&alg, 0x06, &curve)) return -1;
        c->key_type = KEY_EC;
        c->curve = OID_EQ(&curve, O_P256) ? EC_P256 : OID_EQ(&curve, O_P384) ? EC_P384 : EC_NONE;
        c->key_bits = c->curve == EC_P256 ? 256 : c->curve == EC_P384 ? 384 : 0;
        return 0;                                 /* other curves parse, but cannot be used */
    }
    c->key_type = KEY_NONE;                       /* unknown key type: the certificate still parses */
    return 0;
}

static int parse_extension(x509 *c, der_t ext)
{
    der_t oid, val, crit;
    int critical = 0;
    if (der_expect(&ext, 0x06, &oid)) return -1;
    if (!der_expect(&ext, 0x01, &crit)) critical = crit.n == 1 && crit.p[0] == 0xFF;
    if (der_expect(&ext, 0x04, &val)) return -1;
    if (oid.n != 3 || oid.p[0] != 0x55 || oid.p[1] != 0x1d) { if (critical) c->unknown_critical = 1; return 0; }
    der_t v = val, s;
    switch (oid.p[2]) {
    case 0x13: {                                  /* basicConstraints */
        der_t x;
        if (der_expect(&v, 0x30, &s)) return -1;
        c->has_bc = 1;
        if (!der_expect(&s, 0x01, &x)) c->is_ca = x.n == 1 && x.p[0] == 0xFF;
        if (!der_expect(&s, 0x02, &x)) {
            if (x.n < 1 || x.n > 2 || (x.p[0] & 0x80)) return -1;
            c->pathlen = 0;
            for (size_t i = 0; i < x.n; i++) c->pathlen = (c->pathlen << 8) | x.p[i];
        }
        return 0;
    }
    case 0x0f: {                                  /* keyUsage */
        der_t b;
        if (der_expect(&v, 0x03, &b) || b.n < 1 || b.n > 3) return -1;
        c->has_ku = 1; c->ku = 0;
        for (size_t i = 0; i + 1 < b.n * 8 && i < 16; i++)
            if (i / 8 + 1 < b.n && ((b.p[1 + i / 8] >> (7 - i % 8)) & 1)) c->ku |= 1u << i;
        return 0;
    }
    case 0x25: {                                  /* extKeyUsage */
        der_t o;
        if (der_expect(&v, 0x30, &s)) return -1;
        c->has_eku = 1;
        while (s.n) {
            if (der_expect(&s, 0x06, &o)) return -1;
            if (OID_EQ(&o, O_EKU_SERVER)) c->eku_server = 1;
            else if (OID_EQ(&o, O_EKU_CLIENT)) c->eku_client = 1;
            else if (OID_EQ(&o, O_EKU_ANY)) c->eku_any = 1;
        }
        return 0;
    }
    case 0x11:                                    /* subjectAltName */
        if (der_expect(&v, 0x30, &s)) return -1;
        c->has_san = 1; c->san = s;
        for (der_t g = s; g.n; ) {
            u8 t;
            if (der_read(&g, &t, NULL, NULL)) return -1;
            if (t == 0x82) c->has_dns_san = 1;
        }
        return 0;
    case 0x1e: {                                  /* nameConstraints */
        der_t x;
        if (der_expect(&v, 0x30, &s)) return -1;
        c->has_nc = 1;
        if (!der_expect(&s, 0xA0, &x)) c->nc_permitted = x;
        if (!der_expect(&s, 0xA1, &x)) c->nc_excluded = x;
        return 0;
    }
    case 0x0e:                                    /* subjectKeyIdentifier */
        if (der_expect(&v, 0x04, &c->ski)) return -1;
        return 0;
    case 0x23: {                                  /* authorityKeyIdentifier */
        if (der_expect(&v, 0x30, &s)) return -1;
        der_t x;
        if (!der_expect(&s, 0x80, &x)) c->aki = x;
        return 0;
    }
    case 0x20: case 0x21: case 0x24: case 0x36: case 0x1f: case 0x12: case 0x09:
        return 0;                                 /* policies, CRL distribution points...: understood enough to ignore */
    }
    if (critical) c->unknown_critical = 1;
    return 0;
}

static void find_cn(x509 *c)
{
    der_t name = c->subject, seq, set, atv, oid, val;
    u8 t;
    if (der_expect(&name, 0x30, &seq)) return;
    while (!der_expect(&seq, 0x31, &set))
        while (!der_expect(&set, 0x30, &atv))
            if (!der_expect(&atv, 0x06, &oid) && OID_EQ(&oid, O_CN) && !der_read(&atv, &t, &val, NULL)) c->cn = val;
}

int x509_parse(x509 *c, const u8 *der, size_t len)
{
    memset(c, 0, sizeof *c);
    c->pathlen = -1;
    c->der = tls_alloc(len);
    if (!c->der) return -1;
    memcpy(c->der, der, len);
    c->len = len;
    der_t all = { c->der, len }, cert, tbs, x, alg2, sig;
    u8 t;
    if (der_expect(&all, 0x30, &cert) || all.n) goto bad;
    if (der_read(&cert, &t, &tbs, &c->tbs) || t != 0x30) goto bad;
    if (der_read(&cert, &t, &alg2, &c->sig_alg_der) || t != 0x30) goto bad;
    if (der_expect(&cert, 0x03, &sig) || sig.n < 1 || sig.p[0] || cert.n) goto bad;
    c->sig.p = sig.p + 1; c->sig.n = sig.n - 1;
    if (x509_parse_sig_alg(alg2, &c->sig_alg, &c->sig_hash, &c->pss_salt)) { c->sig_alg = SIGALG_NONE; }
    c->version = 1;
    if (!der_expect(&tbs, 0xA0, &x)) {
        der_t v;
        if (der_expect(&x, 0x02, &v) || v.n != 1 || v.p[0] > 2) goto bad;
        c->version = v.p[0] + 1;
    }
    if (der_expect(&tbs, 0x02, &c->serial)) goto bad;
    der_t inner_alg;
    if (der_expect(&tbs, 0x30, &inner_alg)) goto bad;
    if (inner_alg.n != alg2.n || memcmp(inner_alg.p, alg2.p, alg2.n)) goto bad;   /* RFC 5280 4.1.1.2 */
    if (der_read(&tbs, &t, NULL, &c->issuer) || t != 0x30) goto bad;
    der_t validity, tv;
    if (der_expect(&tbs, 0x30, &validity)) goto bad;
    if (der_read(&validity, &t, &tv, NULL) || x509_parse_time(t, tv, &c->not_before)) goto bad;
    if (der_read(&validity, &t, &tv, NULL) || x509_parse_time(t, tv, &c->not_after)) goto bad;
    if (der_read(&tbs, &t, NULL, &c->subject) || t != 0x30) goto bad;
    der_t spki_in;
    if (der_read(&tbs, &t, &spki_in, &c->spki) || t != 0x30 || parse_spki(c, spki_in)) goto bad;
    der_expect(&tbs, 0x81, &x);                   /* issuerUniqueID */
    der_expect(&tbs, 0x82, &x);                   /* subjectUniqueID */
    if (!der_expect(&tbs, 0xA3, &x)) {
        der_t exts, ext;
        if (c->version != 3 || der_expect(&x, 0x30, &exts) || x.n) goto bad;
        while (exts.n) if (der_expect(&exts, 0x30, &ext) || parse_extension(c, ext)) goto bad;
    }
    if (tbs.n) goto bad;
    find_cn(c);
    hash_once(hash_get(HASH_SHA1), c->der, c->len, c->sha1);
    hash_once(hash_get(HASH_SHA256), c->der, c->len, c->sha256);
    return 0;
bad:
    tls_free(c->der);
    memset(c, 0, sizeof *c);
    return -1;
}

void x509_free(x509 *c) { if (c) { tls_free(c->der); memset(c, 0, sizeof *c); } }
x509 *x509_new(const u8 *der, size_t len)
{
    x509 *c = tls_alloc(sizeof *c);
    if (c && x509_parse(c, der, len)) { tls_free(c); c = NULL; }
    return c;
}
void x509_delete(x509 *c) { if (c) { x509_free(c); tls_free(c); } }

int x509_self_issued(const x509 *c)
{
    return c->issuer.n == c->subject.n && !memcmp(c->issuer.p, c->subject.p, c->issuer.n);
}

int x509_get_rsa(const x509 *c, rsa_key *k)
{
    if (c->key_type != KEY_RSA || c->rsa_n.n > BN_MAX_LIMBS * 8 - 8 || c->key_bits < 1024) return -1;
    memset(k, 0, sizeof *k);
    bn_from_bytes(&k->n, c->rsa_n.p, c->rsa_n.n);
    bn_from_bytes(&k->e, c->rsa_e.p, c->rsa_e.n);
    k->bytes = (bn_bits(&k->n) + 7) / 8;
    return 0;
}

int x509_verify_hash(const x509 *signer, int alg, int hash, int pss_salt, const u8 *digest,
                     const u8 *sig, size_t siglen)
{
    const hash_desc *h = hash_get(hash);
    if (!h) return -1;
    if (alg == SIGALG_ECDSA) {
        u8 r[EC_MAX_BYTES], s[EC_MAX_BYTES];
        int sz = ec_size(signer->curve);
        if (signer->key_type != KEY_EC || !sz || ecdsa_sig_from_der(sig, siglen, sz, r, s)) return -1;
        return ecdsa_verify(signer->curve, signer->key.p, signer->key.n, digest, h->size, r, s);
    }
    if (alg == SIGALG_RSA_PKCS1 || alg == SIGALG_RSA_PSS) {
        rsa_key *k = tls_alloc(sizeof *k);
        int r = -1;
        if (k && !x509_get_rsa(signer, k))
            r = alg == SIGALG_RSA_PKCS1 ? rsa_pkcs1_verify(k, hash, digest, sig, siglen)
                                        : rsa_pss_verify(k, hash, digest, sig, siglen, pss_salt);
        tls_free(k);
        return r;
    }
    return -1;
}

int x509_verify_data(const x509 *signer, int alg, int hash, int pss_salt, const u8 *data, size_t len,
                     const u8 *sig, size_t siglen)
{
    u8 d[HASH_MAX];
    const hash_desc *h = hash_get(hash);
    if (!h) return -1;
    hash_once(h, data, len, d);
    return x509_verify_hash(signer, alg, hash, pss_salt, d, sig, siglen);
}

int x509_signed_by(const x509 *c, const x509 *issuer)
{
    if (c->sig_alg == SIGALG_NONE || c->sig_hash == HASH_SHA1) return -1;   /* SHA-1 signatures are refused */
    return x509_verify_data(issuer, c->sig_alg, c->sig_hash, c->pss_salt, c->tbs.p, c->tbs.n, c->sig.p, c->sig.n);
}

/* ---- names -------------------------------------------------------------------------------- */
static const struct { const char *oid; size_t n; const char *name; } attr_names[] = {
    { "\x55\x04\x03", 3, "CN" }, { "\x55\x04\x0a", 3, "O" }, { "\x55\x04\x0b", 3, "OU" }, { "\x55\x04\x06", 3, "C" },
    { "\x55\x04\x07", 3, "L" }, { "\x55\x04\x08", 3, "S" }, { "\x55\x04\x05", 3, "SERIALNUMBER" },
    { "\x2a\x86\x48\x86\xf7\x0d\x01\x09\x01", 9, "E" }, { "\x09\x92\x26\x89\x93\xf2\x2c\x64\x01\x19", 10, "DC" },
};

static size_t put_value(char *out, size_t pos, size_t max, u8 tag, der_t v)
{
    if (tag == 0x1E) {                            /* BMPString: UTF-16BE -> UTF-8 */
        for (size_t i = 0; i + 1 < v.n; i += 2) {
            u32 ch = (u32)(v.p[i] << 8 | v.p[i + 1]);
            u8 b[3]; int k = 0;
            if (ch < 0x80) b[k++] = (u8)ch;
            else if (ch < 0x800) { b[k++] = (u8)(0xC0 | ch >> 6); b[k++] = (u8)(0x80 | (ch & 63)); }
            else { b[k++] = (u8)(0xE0 | ch >> 12); b[k++] = (u8)(0x80 | (ch >> 6 & 63)); b[k++] = (u8)(0x80 | (ch & 63)); }
            for (int j = 0; j < k; j++) if (pos + 1 < max) out[pos++] = (char)b[j];
        }
        return pos;
    }
    for (size_t i = 0; i < v.n; i++) if (pos + 1 < max) out[pos++] = (char)v.p[i];
    return pos;
}

int x509_name_attr(const der_t *name, const u8 *oid, size_t oidlen, char *out, size_t max)
{
    der_t n = *name, seq, set, atv, o, val;
    u8 t;
    int found = 0;
    if (max) out[0] = 0;
    if (der_expect(&n, 0x30, &seq)) return 0;
    while (!der_expect(&seq, 0x31, &set))
        while (!der_expect(&set, 0x30, &atv))
            if (!der_expect(&atv, 0x06, &o) && o.n == oidlen && !memcmp(o.p, oid, oidlen) && !der_read(&atv, &t, &val, NULL)) {
                size_t p = put_value(out, 0, max, t, val);
                if (max) out[p] = 0;
                found = (int)p ? (int)p : 1;
            }
    return found;
}

int x509_name_string(const der_t *name, char *out, size_t max)
{
    der_t n = *name, seq, set, atv, o, val;
    u8 t;
    size_t pos = 0;
    if (!max) return 0;
    out[0] = 0;
    if (der_expect(&n, 0x30, &seq)) return 0;
    /* most specific first, like Windows: walk the RDNs in reverse */
    der_t rdns[32];
    int nr = 0;
    while (nr < 32 && !der_expect(&seq, 0x31, &rdns[nr])) nr++;
    for (int i = nr - 1; i >= 0; i--) {
        set = rdns[i];
        while (!der_expect(&set, 0x30, &atv)) {
            if (der_expect(&atv, 0x06, &o) || der_read(&atv, &t, &val, NULL)) continue;
            const char *label = NULL;
            for (size_t k = 0; k < sizeof attr_names / sizeof attr_names[0]; k++)
                if (o.n == attr_names[k].n && !memcmp(o.p, attr_names[k].oid, o.n)) label = attr_names[k].name;
            if (!label) label = "OID";
            if (pos && pos + 2 < max) { out[pos++] = ','; out[pos++] = ' '; }
            for (const char *l = label; *l; l++) if (pos + 1 < max) out[pos++] = *l;
            if (pos + 1 < max) out[pos++] = '=';
            pos = put_value(out, pos, max, t, val);
        }
    }
    out[pos] = 0;
    return (int)pos;
}

/* ---- host names ------------------------------------------------------------------------------ */
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int name_eq(const u8 *a, size_t an, const char *b, size_t bn)
{
    if (an != bn) return 0;
    for (size_t i = 0; i < an; i++) if (lc(a[i]) != lc((u8)b[i])) return 0;
    return 1;
}

/* pattern: "host.example" or "*.example" (one whole leftmost label, at least two labels after it) */
static int dns_match(const u8 *pat, size_t pn, const char *host)
{
    size_t hn = strlen(host);
    if (hn && host[hn - 1] == '.') hn--;
    if (pn && pat[pn - 1] == '.') pn--;
    if (!pn || !hn) return 0;
    for (size_t i = 0; i < pn; i++) if (!pat[i] || pat[i] > 0x7E) return 0;
    if (pn >= 2 && pat[0] == '*' && pat[1] == '.') {
        const u8 *rest = pat + 1;                  /* ".example.com" */
        size_t rn = pn - 1, dots = 0;
        for (size_t i = 1; i < rn; i++) if (rest[i] == '.') dots++;
        if (dots < 1) return 0;                    /* "*.com" is not allowed */
        for (size_t i = 1; i < rn; i++) if (rest[i] == '*') return 0;
        const char *dot = NULL;
        for (size_t i = 0; i < hn; i++) if (host[i] == '.') { dot = host + i; break; }
        if (!dot || dot == host) return 0;         /* the wildcard matches exactly one non-empty label */
        if (host[0] == 'x' && host[1] == 'n' && host[2] == '-' && host[3] == '-') return 0;   /* no wildcard for IDN A-labels */
        return name_eq(rest, rn, dot, hn - (size_t)(dot - host));
    }
    for (size_t i = 0; i < pn; i++) if (pat[i] == '*') return 0;
    return name_eq(pat, pn, host, hn);
}

static int parse_ipv4(const char *s, u8 out[4])
{
    int part = 0, val = -1;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') { val = (val < 0 ? 0 : val) * 10 + (*s - '0'); if (val > 255) return 0; }
        else if (*s == '.' || !*s) {
            if (val < 0 || part > 3) return 0;
            out[part++] = (u8)val; val = -1;
            if (!*s) break;
        } else return 0;
    }
    return part == 4;
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int parse_ipv6(const char *s, u8 out[16])
{
    u16 w[8]; int n = 0, gap = -1;
    if (*s == '[') s++;
    if (s[0] == ':' && s[1] == ':') { gap = 0; s += 2; }
    while (*s && *s != ']' && *s != '%') {
        int v = 0, d = 0;
        while (hexv(*s) >= 0 && d < 4) { v = v * 16 + hexv(*s++); d++; }
        if (!d || n >= 8) return 0;
        w[n++] = (u16)v;
        if (*s == ':') { s++; if (*s == ':') { if (gap >= 0) return 0; gap = n; s++; } else if (!*s) return 0; }
        else if (*s && *s != ']' && *s != '%') return 0;
    }
    if (gap < 0 && n != 8) return 0;
    if (gap >= 0 && n > 7) return 0;
    memset(out, 0, 16);
    int tail = gap < 0 ? 0 : n - gap;
    for (int i = 0; i < (gap < 0 ? n : gap); i++) { out[2 * i] = (u8)(w[i] >> 8); out[2 * i + 1] = (u8)w[i]; }
    for (int i = 0; i < tail; i++) { int k = 8 - tail + i; out[2 * k] = (u8)(w[gap + i] >> 8); out[2 * k + 1] = (u8)w[gap + i]; }
    return 1;
}
static int host_ip(const char *host, u8 ip[16])   /* 4 or 16 if an IP literal, else 0 */
{
    if (parse_ipv4(host, ip)) return 4;
    for (const char *p = host; *p; p++) if (*p == ':') return parse_ipv6(host, ip) ? 16 : 0;
    return 0;
}

int x509_match_host(const x509 *c, const char *host)
{
    u8 ip[16];
    int iplen = host_ip(host, ip);
    if (c->has_san) {
        der_t g = c->san, v;
        u8 t;
        while (!der_read(&g, &t, &v, NULL)) {
            if (t == 0x82 && !iplen && dns_match(v.p, v.n, host)) return 1;
            if (t == 0x87 && iplen && v.n == (size_t)iplen && !memcmp(v.p, ip, v.n)) return 1;
        }
        if (c->has_dns_san || iplen) return 0;
    }
    /* no dNSName SAN: the subject's CN (legacy; Windows does this too) */
    if (!iplen && c->cn.n && dns_match(c->cn.p, c->cn.n, host)) return 1;
    return 0;
}

/* ---- name constraints ---------------------------------------------------------------------------- */
static int dns_within(const u8 *name, size_t nn, const u8 *base, size_t bn)
{
    if (!bn) return 1;                             /* empty constraint: every name */
    if (base[0] == '.') {                          /* ".example.com": subdomains only */
        return nn > bn && name_eq(name + nn - bn, bn, (const char *)base, bn);
    }
    if (nn == bn) return name_eq(name, nn, (const char *)base, bn);
    return nn > bn && name[nn - bn - 1] == '.' && name_eq(name + nn - bn, bn, (const char *)base, bn);
}
static int ip_within(const u8 *ip, size_t n, const u8 *c, size_t cn)   /* c = address || mask */
{
    if (cn != 2 * n) return 0;
    for (size_t i = 0; i < n; i++) if ((ip[i] & c[n + i]) != (c[i] & c[n + i])) return 0;
    return 1;
}
/* does `name` (type 0x82 dNSName or 0x87 iPAddress) fall in any subtree of this type? -1 if no subtree of the type */
static int in_subtrees(der_t trees, u8 type, const u8 *name, size_t nn)
{
    der_t st, base;
    u8 t;
    int any = 0;
    while (!der_expect(&trees, 0x30, &st)) {
        der_t v;
        if (der_read(&st, &t, &v, &base) || t != type) continue;
        any = 1;
        if (type == 0x82 ? dns_within(name, nn, v.p, v.n) : ip_within(name, nn, v.p, v.n)) return 1;
    }
    return any ? 0 : -1;
}
static int nc_name_ok(const x509 *ca, u8 type, const u8 *name, size_t nn)
{
    if (ca->nc_excluded.n && in_subtrees(ca->nc_excluded, type, name, nn) == 1) return 0;
    if (ca->nc_permitted.n && in_subtrees(ca->nc_permitted, type, name, nn) == 0) return 0;
    return 1;
}
static int nc_cert_ok(const x509 *ca, const x509 *c)
{
    if (c->has_san) {
        der_t g = c->san, v;
        u8 t;
        while (!der_read(&g, &t, &v, NULL))
            if ((t == 0x82 || t == 0x87) && !nc_name_ok(ca, t, v.p, v.n)) return 0;
    }
    if (!c->has_dns_san && c->cn.n) {              /* the CN may be used as a host name */
        int dns = 1;
        for (size_t i = 0; i < c->cn.n; i++) if (c->cn.p[i] == ' ' || c->cn.p[i] == '@') dns = 0;
        if (dns && !nc_name_ok(ca, 0x82, c->cn.p, c->cn.n)) return 0;
    }
    return 1;
}

/* ---- base64 and PEM -------------------------------------------------------------------------------- */
static int b64v(int c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 :
           c == '+' ? 62 : c == '/' ? 63 : -1;
}
int base64_decode(const char *in, size_t len, u8 *out, size_t max)
{
    u32 acc = 0;
    int bits = 0, pad = 0;
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        int c = (u8)in[i];
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
        if (c == '=') { pad++; continue; }
        int v = b64v(c);
        if (v < 0 || pad) return -1;
        acc = (acc << 6) | (u32)v; bits += 6;
        if (bits >= 8) { bits -= 8; if (n >= max) return -1; out[n++] = (u8)(acc >> bits); }
    }
    return pad > 2 ? -1 : (int)n;
}
int base64_encode(const u8 *in, size_t len, char *out, size_t max, int line)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = 0, col = 0;
    for (size_t i = 0; i < len; i += 3) {
        u32 v = (u32)in[i] << 16 | (i + 1 < len ? (u32)in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        char q[4] = { tab[v >> 18], tab[(v >> 12) & 63], i + 1 < len ? tab[(v >> 6) & 63] : '=', i + 2 < len ? tab[v & 63] : '=' };
        for (int k = 0; k < 4; k++) { if (n + 1 >= max) return -1; out[n++] = q[k]; }
        col += 4;
        if (line && col == 64 && i + 3 < len) { if (n + 1 >= max) return -1; out[n++] = '\n'; col = 0; }
    }
    if (n >= max) return -1;
    out[n] = 0;
    return (int)n;
}

static const char *find_str(const char *t, size_t len, size_t from, const char *s)
{
    size_t sl = strlen(s);
    for (size_t i = from; i + sl <= len; i++) if (!memcmp(t + i, s, sl)) return t + i;
    return NULL;
}
int pem_next(const char *text, size_t len, size_t *pos, char *label, size_t lmax, u8 **der, size_t *dlen)
{
    const char *b = find_str(text, len, *pos, "-----BEGIN ");
    if (!b) return -1;
    const char *le = find_str(text, len, (size_t)(b - text) + 11, "-----");
    if (!le) return -1;
    size_t ll = (size_t)(le - (b + 11));
    if (ll + 1 > lmax) return -1;
    memcpy(label, b + 11, ll); label[ll] = 0;
    const char *body = le + 5;
    const char *e = find_str(text, len, (size_t)(body - text), "-----END ");
    if (!e) return -1;
    size_t bl = (size_t)(e - body);
    *der = tls_alloc(bl);
    int n = *der ? base64_decode(body, bl, *der, bl) : -1;
    const char *after = find_str(text, len, (size_t)(e - text) + 9, "-----");
    *pos = after ? (size_t)(after - text) + 5 : len;
    if (n < 0) { tls_free(*der); *der = NULL; return -2; }
    *dlen = (size_t)n;
    return 0;
}

/* ---- private keys ------------------------------------------------------------------------------------ */
static int int_to_bn(der_t *s, bn *out)
{
    der_t v;
    if (der_expect(s, 0x02, &v) || v.n > BN_MAX_LIMBS * 8) return -1;
    bn_from_bytes(out, v.p, v.n);
    return 0;
}
static int parse_rsa_priv(tls_privkey *k, der_t d)
{
    der_t seq, ver;
    if (der_expect(&d, 0x30, &seq) || der_expect(&seq, 0x02, &ver)) return -1;
    rsa_key *r = tls_alloc(sizeof *r);
    if (!r) return -1;
    memset(r, 0, sizeof *r);
    if (int_to_bn(&seq, &r->n) || int_to_bn(&seq, &r->e) || int_to_bn(&seq, &r->d) || int_to_bn(&seq, &r->p) ||
        int_to_bn(&seq, &r->q) || int_to_bn(&seq, &r->dp) || int_to_bn(&seq, &r->dq) || int_to_bn(&seq, &r->qinv) ||
        rsa_complete_key(r)) { tls_wipe(r, sizeof *r); tls_free(r); return -1; }
    k->type = KEY_RSA; k->rsa = r;
    return 0;
}
static int parse_ec_priv(tls_privkey *k, der_t d, int curve)
{
    der_t seq, ver, priv, x;
    if (der_expect(&d, 0x30, &seq) || der_expect(&seq, 0x02, &ver) || der_expect(&seq, 0x04, &priv)) return -1;
    if (!der_expect(&seq, 0xA0, &x)) {
        der_t oid;
        if (der_expect(&x, 0x06, &oid)) return -1;
        curve = OID_EQ(&oid, O_P256) ? EC_P256 : OID_EQ(&oid, O_P384) ? EC_P384 : EC_NONE;
    }
    int sz = ec_size(curve);
    if (!sz || priv.n > (size_t)sz) return -1;
    memset(k->ec_priv, 0, sizeof k->ec_priv);
    memcpy(k->ec_priv + sz - priv.n, priv.p, priv.n);
    k->type = KEY_EC; k->curve = curve;
    return ec_pubkey(curve, k->ec_priv, k->ec_pub);
}
int privkey_parse(tls_privkey *k, const u8 *der, size_t len)
{
    memset(k, 0, sizeof *k);
    der_t d = { der, len }, seq, ver, alg, oid, key;
    der_t probe = d;
    if (der_expect(&probe, 0x30, &seq) || der_expect(&seq, 0x02, &ver)) return -1;
    if (!der_expect(&seq, 0x30, &alg)) {           /* PKCS #8 */
        if (der_expect(&alg, 0x06, &oid) || der_expect(&seq, 0x04, &key)) return -1;
        if (OID_EQ(&oid, O_RSA)) return parse_rsa_priv(k, key);
        if (OID_EQ(&oid, O_EC_PUBKEY)) {
            der_t c;
            if (der_expect(&alg, 0x06, &c)) return -1;
            return parse_ec_priv(k, key, OID_EQ(&c, O_P256) ? EC_P256 : OID_EQ(&c, O_P384) ? EC_P384 : EC_NONE);
        }
        return -1;
    }
    if (der_peek(&seq) == 0x04) return parse_ec_priv(k, d, EC_NONE);   /* SEC 1 */
    return parse_rsa_priv(k, d);                                        /* PKCS #1 */
}
int privkey_parse_pem(tls_privkey *k, const char *pem, size_t len)
{
    size_t pos = 0;
    char label[64];
    u8 *der;
    size_t dl;
    while (pem_next(pem, len, &pos, label, sizeof label, &der, &dl) >= 0) {
        int r = -1;
        if (!strcmp(label, "PRIVATE KEY") || !strcmp(label, "RSA PRIVATE KEY") || !strcmp(label, "EC PRIVATE KEY"))
            r = privkey_parse(k, der, dl);
        tls_wipe(der, dl); tls_free(der);
        if (!r) return 0;
    }
    return -1;
}
void privkey_free(tls_privkey *k)
{
    if (k->rsa) { tls_wipe(k->rsa, sizeof *k->rsa); tls_free(k->rsa); }
    tls_wipe(k, sizeof *k);
}

/* ---- store ------------------------------------------------------------------------------------------- */
void x509_store_init(x509_store *s) { memset(s, 0, sizeof *s); }
void x509_store_free(x509_store *s)
{
    for (int i = 0; i < s->n; i++) x509_delete(s->certs[i]);
    tls_free(s->certs);
    memset(s, 0, sizeof *s);
}
const x509 *x509_store_find_der(const x509_store *s, const u8 *der, size_t len)
{
    for (int i = 0; i < s->n; i++) if (s->certs[i]->len == len && !memcmp(s->certs[i]->der, der, len)) return s->certs[i];
    return NULL;
}
int x509_store_add(x509_store *s, const u8 *der, size_t len)
{
    if (x509_store_find_der(s, der, len)) return 1;
    x509 *c = x509_new(der, len);
    if (!c) return -1;
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 64;
        x509 **nn = tls_realloc(s->certs, sizeof *nn * (size_t)nc);
        if (!nn) { x509_delete(c); return -1; }
        s->certs = nn; s->cap = nc;
    }
    s->certs[s->n++] = c;
    return 0;
}
int x509_store_add_pem(x509_store *s, const char *pem, size_t len)
{
    size_t pos = 0;
    char label[64];
    u8 *der;
    size_t dl;
    int added = 0, r;
    while ((r = pem_next(pem, len, &pos, label, sizeof label, &der, &dl)) != -1) {
        if (r == 0 && (!strcmp(label, "CERTIFICATE") || !strcmp(label, "TRUSTED CERTIFICATE")) && x509_store_add(s, der, dl) == 0) added++;
        tls_free(der);
    }
    return added;
}

/* ---- path validation ----------------------------------------------------------------------------------- */
const char *x509_error_names[] = { "ok", "certificate could not be parsed", "untrusted root", "missing intermediate (partial chain)",
    "expired or not yet valid", "bad signature", "basic constraints", "key usage", "name constraints", "host name mismatch",
    "unknown critical extension", "revoked by its issuer" };

static int same_name(const der_t *a, const der_t *b) { return a->n == b->n && !memcmp(a->p, b->p, a->n); }
static int in_chain(const x509_chain *ch, const x509 *c)
{
    for (int i = 0; i < ch->n; i++) if (ch->certs[i]->len == c->len && !memcmp(ch->certs[i]->der, c->der, c->len)) return 1;
    return 0;
}
/* the trust anchor for c: a store certificate equal to c, or with c's subject and key */
static const x509 *anchor_of(const x509_store *roots, const x509 *c)
{
    if (!roots) return NULL;
    for (int i = 0; i < roots->n; i++) {
        const x509 *r = roots->certs[i];
        if (r->len == c->len && !memcmp(r->der, c->der, c->len)) return r;
        if (same_name(&r->subject, &c->subject) && r->spki.n == c->spki.n && !memcmp(r->spki.p, c->spki.p, c->spki.n)) return r;
    }
    return NULL;
}
static int aki_matches(const x509 *c, const x509 *issuer)
{
    return !c->aki.n || !issuer->ski.n || (c->aki.n == issuer->ski.n && !memcmp(c->aki.p, issuer->ski.p, c->aki.n));
}

int x509_verify_chain(const x509_store *roots, x509 *const *peer, int npeer, const char *host,
                      s64 now, int purpose, x509_chain *ch)
{
    memset(ch, 0, sizeof *ch);
    if (npeer < 1 || !peer[0]) { ch->error = X509_E_PARSE; return ch->error; }
    ch->certs[ch->n++] = peer[0];
    int sig_failed = 0;
    for (;;) {
        const x509 *cur = ch->certs[ch->n - 1];
        const x509 *a = anchor_of(roots, cur);
        if (a) { ch->certs[ch->n - 1] = a; ch->trusted = 1; break; }
        if (ch->n >= X509_MAX_CHAIN) { ch->status |= X509_TRUST_PARTIAL_CHAIN; break; }
        const x509 *found = NULL;
        int pass;
        /* candidates: the store first, then what the peer sent; AKI/SKI agreement first, then any */
        for (pass = 0; pass < 4 && !found; pass++) {
            int from_store = pass < 2, need_aki = !(pass & 1);
            int count = from_store ? (roots ? roots->n : 0) : npeer;
            for (int i = 0; i < count && !found; i++) {
                const x509 *cand = from_store ? roots->certs[i] : peer[i];
                if (!cand || cand == cur || !same_name(&cand->subject, &cur->issuer) || in_chain(ch, cand)) continue;
                if (need_aki && !aki_matches(cur, cand)) continue;
                if (x509_signed_by(cur, cand)) { sig_failed = 1; continue; }
                found = cand;
            }
        }
        if (!found) {
            if (x509_self_issued(cur) && !x509_signed_by(cur, cur)) ch->status |= X509_TRUST_UNTRUSTED_ROOT;
            else if (sig_failed) ch->status |= X509_TRUST_NOT_SIGNATURE_VALID;
            else ch->status |= X509_TRUST_PARTIAL_CHAIN;
            break;
        }
        ch->certs[ch->n++] = found;
    }
    /* checks on every element */
    for (int i = 0; i < ch->n; i++) {
        const x509 *c = ch->certs[i];
        u32 st = 0;
        int is_anchor = ch->trusted && i == ch->n - 1;
        if (now < c->not_before || now > c->not_after) st |= X509_TRUST_NOT_TIME_VALID;
        if (c->unknown_critical && !is_anchor) st |= X509_TRUST_INVALID_EXTENSION;
        if (i > 0) {                               /* a CA */
            int v1_anchor = is_anchor && c->version < 3;
            if (!v1_anchor && (!c->has_bc || !c->is_ca)) st |= X509_TRUST_INVALID_BASIC_CONSTRAINTS;
            if (c->pathlen >= 0) {                 /* intermediate CAs between this one and the leaf */
                int below = 0;
                for (int j = 1; j < i; j++) if (!x509_self_issued(ch->certs[j])) below++;
                if (below > c->pathlen) st |= X509_TRUST_INVALID_BASIC_CONSTRAINTS;
            }
            if (c->has_ku && !(c->ku & KU_KEY_CERT_SIGN)) st |= X509_TRUST_NOT_VALID_FOR_USAGE;
            if (!is_anchor && c->has_eku && !c->eku_any &&
                !((purpose == X509_PURPOSE_SERVER && c->eku_server) || (purpose == X509_PURPOSE_CLIENT && c->eku_client)))
                st |= X509_TRUST_NOT_VALID_FOR_USAGE;
            if (c->has_nc)
                for (int j = 0; j < i; j++)
                    if (!(j > 0 && x509_self_issued(ch->certs[j])) && !nc_cert_ok(c, ch->certs[j])) st |= X509_TRUST_INVALID_NAME_CONSTRAINTS;
        } else {                                   /* the end entity */
            if (c->has_ku && !(c->ku & (KU_DIGITAL_SIGNATURE | KU_KEY_ENCIPHERMENT | KU_KEY_AGREEMENT))) st |= X509_TRUST_NOT_VALID_FOR_USAGE;
            if (c->has_eku && !c->eku_any &&
                !((purpose == X509_PURPOSE_SERVER && c->eku_server) || (purpose == X509_PURPOSE_CLIENT && c->eku_client)))
                st |= X509_TRUST_NOT_VALID_FOR_USAGE;
            if (c->has_bc && c->is_ca && purpose == X509_PURPOSE_SERVER && ch->n > 1) { /* a CA used as a server: allowed (rare), no flag */ }
        }
        ch->elem_status[i] = st;
        ch->status |= st;
    }
    /* the first problem, in the order Windows reports them */
    u32 s = ch->status;
    if (s & X509_TRUST_NOT_SIGNATURE_VALID) ch->error = X509_E_SIGNATURE;
    else if (s & X509_TRUST_UNTRUSTED_ROOT) ch->error = X509_E_UNTRUSTED;
    else if (s & X509_TRUST_PARTIAL_CHAIN) ch->error = X509_E_PARTIAL;
    else if (s & X509_TRUST_NOT_TIME_VALID) ch->error = X509_E_EXPIRED;
    else if (s & X509_TRUST_INVALID_BASIC_CONSTRAINTS) ch->error = X509_E_BASIC_CONSTRAINTS;
    else if (s & X509_TRUST_INVALID_NAME_CONSTRAINTS) ch->error = X509_E_NAME_CONSTRAINTS;
    else if (s & X509_TRUST_NOT_VALID_FOR_USAGE) ch->error = X509_E_USAGE;
    else if (s & X509_TRUST_INVALID_EXTENSION) ch->error = X509_E_EXTENSION;
    else if (host && *host && !x509_match_host(peer[0], host)) ch->error = X509_E_HOSTNAME;
    else ch->error = X509_OK;
    return ch->error;
}
