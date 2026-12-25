/*
 * revoke.c - is a certificate revoked? Reads what its issuer says: OCSP responses (RFC 6960; stapled in the TLS handshake
 * or fetched, net/http/revfetch.c) and certificate revocation lists (RFC 5280). Everything here comes from the network: an
 * answer counts only if it is signed by the issuer, or for OCSP by a certificate the issuer made for that, if it is about
 * this certificate and if it is current (5 minutes of clock error are allowed).
 */
#include "x509.h"
#define SKEW 300

int x509_ext(const x509 *c, const u8 *oid, size_t n, der_t *value)
{
    der_t t = c->tbs, b, v, list, e, o;
    u8 tag;
    if (der_expect(&t, 0x30, &b)) return -1;
    while (!der_read(&b, &tag, &v, NULL)) {
        if (tag != 0xA3) continue;
        if (der_expect(&v, 0x30, &list)) return -1;
        while (!der_expect(&list, 0x30, &e)) {
            if (der_expect(&e, 0x06, &o)) return -1;
            if (der_peek(&e) == 1 && der_expect(&e, 0x01, &v)) return -1;
            if (der_expect(&e, 0x04, &v)) return -1;
            if (der_oid_eq(&o, oid, n)) { *value = v; return 0; }
        }
    }
    return -1;
}
#define EXT(c, oid, v) x509_ext(c, (const u8 *)(oid), sizeof(oid) - 1, v)
static int http_uri(der_t g, char *out, size_t max)                  /* the first http URI of GeneralNames */
{
    der_t v;
    u8 tag;
    while (!der_read(&g, &tag, &v, NULL)) {
        if (tag != 0x86 || v.n < 8 || v.n >= max || memcmp(v.p, "http://", 7)) continue;
        for (size_t i = 0; i < v.n; i++) if (v.p[i] <= 32 || v.p[i] >= 127) return -1;
        memcpy(out, v.p, v.n); out[v.n] = 0;
        return 0;
    }
    return -1;
}
int x509_ocsp_url(const x509 *c, char *out, size_t max)
{
    der_t v, l, a, o;
    if (EXT(c, "\x2B\x06\x01\x05\x05\x07\x01\x01", &v) || der_expect(&v, 0x30, &l)) return -1;       /* authorityInfoAccess */
    while (!der_expect(&l, 0x30, &a)) if (!der_expect(&a, 0x06, &o) && OID_EQ(&o, "\x2B\x06\x01\x05\x05\x07\x30\x01") && !http_uri(a, out, max)) return 0;
    return -1;
}
int x509_crl_url(const x509 *c, char *out, size_t max)
{
    der_t v, l, d, n, f;
    if (EXT(c, "\x55\x1D\x1F", &v) || der_expect(&v, 0x30, &l)) return -1;                            /* cRLDistributionPoints */
    while (!der_expect(&l, 0x30, &d)) if (!der_expect(&d, 0xA0, &n) && !der_expect(&n, 0xA0, &f) && !http_uri(f, out, max)) return 0;
    return -1;
}

/* ---- OCSP ---- */
static int key_bits(const x509 *c, der_t *k)                         /* the public key's BIT STRING without the count of unused bits */
{
    der_t s = c->spki, b, x;
    if (der_expect(&s, 0x30, &b) || der_expect(&b, 0x30, &x) || der_expect(&b, 0x03, &x) || x.n < 2) return -1;
    k->p = x.p + 1; k->n = x.n - 1;
    return 0;
}
static u8 *put(u8 *p, u8 tag, const u8 *d, size_t n) { *p++ = tag; *p++ = (u8)n; memcpy(p, d, n); return p + n; }      /* (n < 128) */
int ocsp_request(const x509 *c, const x509 *issuer, u8 *out, size_t max)
{
    u8 h[20], id[128], *p = id;
    der_t k;
    if (c->serial.n > 40 || key_bits(issuer, &k) || max < 128) return -1;
    static const u8 sha1[] = { 0x30, 0x09, 0x06, 0x05, 0x2B, 0x0E, 0x03, 0x02, 0x1A, 0x05, 0x00 };
    memcpy(p, sha1, sizeof sha1); p += sizeof sha1;
    hash_once(hash_get(HASH_SHA1), issuer->subject.p, issuer->subject.n, h); p = put(p, 4, h, 20);
    hash_once(hash_get(HASH_SHA1), k.p, k.n, h); p = put(p, 4, h, 20);
    p = put(p, 2, c->serial.p, c->serial.n);
    size_t n = (size_t)(p - id);
    p = out;
    for (int i = 5; i > 0; i--) { *p++ = 0x30; *p++ = (u8)(n + 2 * (size_t)(i - 1)); }       /* OCSPRequest, TBSRequest, the list, Request, CertID */
    memcpy(p, id, n);
    return (int)(p - out + (int)n);
}
static int cert_id_is(der_t id, const x509 *c, const x509 *issuer)
{
    der_t alg, o, nh, kh, sn, k;
    u8 h[HASH_MAX];
    if (der_expect(&id, 0x30, &alg) || der_expect(&alg, 0x06, &o) || der_expect(&id, 0x04, &nh) || der_expect(&id, 0x04, &kh) || der_expect(&id, 0x02, &sn)) return 0;
    const hash_desc *H = hash_get(OID_EQ(&o, "\x2B\x0E\x03\x02\x1A") ? HASH_SHA1 : OID_EQ(&o, "\x60\x86\x48\x01\x65\x03\x04\x02\x01") ? HASH_SHA256 : HASH_NONE);
    if (!H || nh.n != H->size || kh.n != H->size || sn.n != c->serial.n || memcmp(sn.p, c->serial.p, sn.n) || key_bits(issuer, &k)) return 0;
    hash_once(H, issuer->subject.p, issuer->subject.n, h);
    if (memcmp(h, nh.p, nh.n)) return 0;
    hash_once(H, k.p, k.n, h);
    return !memcmp(h, kh.p, kh.n);
}
static int signed_ok(const x509 *who, der_t data, der_t alg, der_t sig)
{
    int sa, sh, salt = -1;
    if (sig.n < 2 || sig.p[0] || x509_parse_sig_alg(alg, &sa, &sh, &salt) || sh == HASH_SHA1) return 0;
    return !x509_verify_data(who, sa, sh, salt, data.p, data.n, sig.p + 1, sig.n - 1);
}
static int may_answer(const x509 *r, const x509 *issuer, s64 now)    /* a certificate the issuer made to sign OCSP with */
{
    der_t v, l, o;
    if (now < r->not_before - SKEW || now > r->not_after + SKEW || x509_signed_by(r, issuer) || EXT(r, "\x55\x1D\x25", &v) || der_expect(&v, 0x30, &l)) return 0;
    while (!der_expect(&l, 0x06, &o)) if (OID_EQ(&o, "\x2B\x06\x01\x05\x05\x07\x03\x09")) return 1;
    return 0;
}
static int current(const rev_info *i, s64 now, s64 oldest) { return i->this_update <= now + SKEW && (i->next_update ? now <= i->next_update + SKEW : now - i->this_update < oldest); }
int ocsp_check(const u8 *der, size_t len, const x509 *c, const x509 *issuer, s64 now, rev_info *out)
{
    der_t d = { der, len }, r, v, b, basic, data, whole, alg, sig, certs, list, one, id, t;
    u8 tag;
    rev_info in;
    memset(out, 0, sizeof *out);
    if (der_expect(&d, 0x30, &r) || der_expect(&r, 0x0A, &v) || v.n != 1 || v.p[0] || der_expect(&r, 0xA0, &v) || der_expect(&v, 0x30, &b) ||
        der_expect(&b, 0x06, &v) || !OID_EQ(&v, "\x2B\x06\x01\x05\x05\x07\x30\x01\x01") || der_expect(&b, 0x04, &v) || der_expect(&v, 0x30, &basic)) return REV_BAD;
    if (der_read(&basic, &tag, &data, &whole) || tag != 0x30 || der_expect(&basic, 0x30, &alg) || der_expect(&basic, 0x03, &sig)) return REV_BAD;
    /* who signed: the issuer itself, or one of the certificates that came along */
    int ok = signed_ok(issuer, whole, alg, sig);
    if (!ok && !der_expect(&basic, 0xA0, &certs) && !der_expect(&certs, 0x30, &list))
        for (int k = 0; k < 4 && !ok && !der_read(&list, &tag, &v, &t); k++) {
            x509 *x = x509_new(t.p, t.n);
            if (x && may_answer(x, issuer, now) && signed_ok(x, whole, alg, sig)) ok = 1;
            x509_delete(x);
        }
    if (!ok) return REV_BAD;
    if (der_peek(&data) == 0xA0) der_read(&data, &tag, &v, NULL);     /* version */
    if (der_read(&data, &tag, &v, NULL) || (tag != 0xA1 && tag != 0xA2) || der_expect(&data, 0x18, &v) || der_expect(&data, 0x30, &list)) return REV_BAD;       /* responderID, producedAt */
    while (!der_expect(&list, 0x30, &one)) {
        memset(&in, 0, sizeof in);
        if (der_expect(&one, 0x30, &id) || der_read(&one, &tag, &v, NULL)) return REV_BAD;
        if (!cert_id_is(id, c, issuer)) continue;
        int st = tag == 0x80 ? REV_GOOD : tag == 0xA1 ? REV_REVOKED : tag == 0x82 ? REV_UNKNOWN : REV_BAD;
        if (st == REV_REVOKED) {
            der_t w, x;
            if (der_expect(&v, 0x18, &w) || x509_parse_time(0x18, w, &in.when)) return REV_BAD;
            if (!der_expect(&v, 0xA0, &w) && !der_expect(&w, 0x0A, &x) && x.n == 1) in.reason = x.p[0];
        }
        if (st == REV_BAD || der_expect(&one, 0x18, &v) || x509_parse_time(0x18, v, &in.this_update)) return REV_BAD;
        if (der_peek(&one) == 0xA0) { der_t w; if (der_expect(&one, 0xA0, &v) || der_expect(&v, 0x18, &w) || x509_parse_time(0x18, w, &in.next_update)) return REV_BAD; }
        if (!current(&in, now, 86400)) return REV_BAD;
        *out = in;
        return st;
    }
    return REV_BAD;
}

/* ---- CRLs ---- */
int crl_check(const u8 *der, size_t len, const x509 *c, const x509 *issuer, s64 now, rev_info *out)
{
    der_t d = { der, len }, l, tbs, whole, alg, sig, v, name, ws, list, e, o;
    u8 tag;
    memset(out, 0, sizeof *out);
    if (der_expect(&d, 0x30, &l) || der_read(&l, &tag, &tbs, &whole) || tag != 0x30 || der_expect(&l, 0x30, &alg) || der_expect(&l, 0x03, &sig)) return REV_BAD;
    if (der_peek(&tbs) == 2) der_read(&tbs, &tag, &v, NULL);          /* version */
    if (der_expect(&tbs, 0x30, &v) || der_read(&tbs, &tag, &name, &ws) || tag != 0x30) return REV_BAD;
    if (ws.n != issuer->subject.n || memcmp(ws.p, issuer->subject.p, ws.n) || (issuer->has_ku && !(issuer->ku & KU_CRL_SIGN))) return REV_BAD;
    if (der_read(&tbs, &tag, &v, NULL) || x509_parse_time(tag, v, &out->this_update)) return REV_BAD;
    if (der_peek(&tbs) == 0x17 || der_peek(&tbs) == 0x18) { der_read(&tbs, &tag, &v, NULL); if (x509_parse_time(tag, v, &out->next_update)) return REV_BAD; }
    if (!current(out, now, 7 * 86400)) return REV_BAD;
    memset(&list, 0, sizeof list);
    if (der_peek(&tbs) == 0x30 && der_expect(&tbs, 0x30, &list)) return REV_BAD;
    if (der_peek(&tbs) == 0xA0) {                                    /* critical extensions: only a distribution point's, without other issuers or some reasons only */
        der_t x, xs;
        if (der_expect(&tbs, 0xA0, &x) || der_expect(&x, 0x30, &xs)) return REV_BAD;
        while (!der_expect(&xs, 0x30, &e)) {
            if (der_expect(&e, 0x06, &o)) return REV_BAD;
            if (der_peek(&e) != 1) continue;
            if (der_expect(&e, 0x01, &v) || !v.n || !v.p[0]) continue;
            der_t idp;
            if (!OID_EQ(&o, "\x55\x1D\x1C") || der_expect(&e, 0x04, &v) || der_expect(&v, 0x30, &idp)) return REV_BAD;
            while (!der_read(&idp, &tag, &v, NULL)) if (tag == 0x83 || tag == 0x84 || (tag == 0x82 && !c->is_ca) || (tag == 0x81 && c->is_ca) || tag == 0x85) return REV_BAD;
        }
    }
    if (!signed_ok(issuer, whole, alg, sig)) return REV_BAD;
    while (!der_expect(&list, 0x30, &e)) {
        der_t sn, x, xs;
        if (der_expect(&e, 0x02, &sn)) return REV_BAD;
        if (sn.n != c->serial.n || memcmp(sn.p, c->serial.p, sn.n)) continue;
        if (der_read(&e, &tag, &v, NULL) || x509_parse_time(tag, v, &out->when)) return REV_BAD;
        if (!der_expect(&e, 0x30, &xs)) while (!der_expect(&xs, 0x30, &x))
            if (!der_expect(&x, 0x06, &o) && OID_EQ(&o, "\x55\x1D\x15") && !der_expect(&x, 0x04, &v)) { der_t r; if (!der_expect(&v, 0x0A, &r) && r.n == 1) out->reason = r.p[0]; }
        return out->reason == 8 ? REV_GOOD : REV_REVOKED;             /* removeFromCRL */
    }
    return list.n ? REV_BAD : REV_GOOD;
}
