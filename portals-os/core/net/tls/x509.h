/*
 * x509.h - DER/ASN.1, X.509 certificates (RFC 5280), PEM, private keys
 * (PKCS #1, SEC 1, PKCS #8), a certificate store and path validation for
 * TLS servers: chain building against trust anchors, validity periods,
 * basic constraints (cA, pathLenConstraint), key usage, extended key usage,
 * name constraints (dNSName and iPAddress subtrees), host name matching
 * (subjectAltName dNSName with one leftmost wildcard label, iPAddress;
 * the subject CN only when there is no dNSName SAN, like Windows).
 */
#ifndef PORTALS_TLS_X509_H
#define PORTALS_TLS_X509_H
#include "crypto.h"

/* ---- DER reader ----------------------------------------------------------- */
typedef struct { const u8 *p; size_t n; } der_t;
int der_read(der_t *d, u8 *tag, der_t *val, der_t *whole);   /* next TLV of d; 0 ok, -1 malformed/end */
int der_expect(der_t *d, u8 tag, der_t *val);                  /* the next TLV must have this tag */
int der_peek(const der_t *d);                                  /* tag of the next TLV, -1 at the end */
int der_oid_eq(const der_t *oid, const u8 *bytes, size_t n);
#define OID_EQ(d, lit) der_oid_eq((d), (const u8 *)(lit), sizeof(lit) - 1)

int x509_parse_time(u8 tag, der_t v, s64 *out);                /* UTCTime / GeneralizedTime */
int x509_parse_sig_alg(der_t alg, int *sa, int *sh, int *salt);        /* contents of an AlgorithmIdentifier */

/* ---- certificates ------------------------------------------------------------ */
enum { KEY_NONE, KEY_RSA, KEY_EC };
enum { SIGALG_NONE, SIGALG_RSA_PKCS1, SIGALG_RSA_PSS, SIGALG_ECDSA };
#define KU_DIGITAL_SIGNATURE 0x001
#define KU_KEY_ENCIPHERMENT  0x004
#define KU_KEY_AGREEMENT     0x010
#define KU_KEY_CERT_SIGN     0x020
#define KU_CRL_SIGN          0x040

typedef struct x509 {
    u8 *der; size_t len;                  /* our own copy of the encoding */
    der_t tbs;                            /* the signed part (whole TLV) */
    int sig_alg, sig_hash, pss_salt;      /* SIGALG_*, HASH_*, PSS salt length */
    der_t sig;                            /* signature bytes */
    int version;                          /* 1, 2 or 3 */
    der_t serial;                         /* INTEGER contents */
    der_t issuer, subject;                /* whole Name TLVs (compared byte for byte) */
    der_t spki;                           /* whole SubjectPublicKeyInfo TLV */
    der_t sig_alg_der;                    /* AlgorithmIdentifier of the signature (whole TLV) */
    s64 not_before, not_after;            /* seconds since 1970 */
    int key_type, curve;                  /* KEY_*, EC_* */
    der_t key;                            /* EC: the point; RSA: RSAPublicKey */
    der_t rsa_n, rsa_e;
    int key_bits;
    int is_ca, pathlen;                   /* pathlen -1: none */
    int has_bc, has_ku, has_eku, has_san, has_nc, has_dns_san;
    u32 ku;                               /* KU_* (bit i = KeyUsage bit i) */
    int eku_server, eku_client, eku_any;
    der_t san;                            /* GeneralNames contents */
    der_t nc_permitted, nc_excluded;      /* GeneralSubtrees contents */
    der_t ski, aki;                       /* key identifiers (contents) */
    der_t cn;                             /* last CN of the subject (value bytes) */
    int unknown_critical;                 /* a critical extension we do not understand */
    u8 sha1[20], sha256[32];              /* thumbprints */
} x509;

int  x509_parse(x509 *c, const u8 *der, size_t len);        /* 0 ok; c owns a copy */
void x509_free(x509 *c);
x509 *x509_new(const u8 *der, size_t len);                   /* heap object, NULL if not a certificate */
void x509_delete(x509 *c);
int  x509_self_issued(const x509 *c);
/* signature over data by the key of `signer` (alg SIGALG_*, hash HASH_*); 0 = valid */
int  x509_verify_data(const x509 *signer, int alg, int hash, int pss_salt, const u8 *data, size_t len,
                      const u8 *sig, size_t siglen);
int  x509_verify_hash(const x509 *signer, int alg, int hash, int pss_salt, const u8 *digest,
                      const u8 *sig, size_t siglen);
int  x509_signed_by(const x509 *c, const x509 *issuer);     /* 0 if issuer's key signed c */
int  x509_match_host(const x509 *c, const char *host);      /* 1 if c is valid for this host name / IP literal */
int  x509_name_string(const der_t *name, char *out, size_t max);   /* "CN=x, O=y, C=z" */
int  x509_name_attr(const der_t *name, const u8 *oid, size_t oidlen, char *out, size_t max);   /* one attribute's value */
int  x509_get_rsa(const x509 *c, rsa_key *k);              /* public key */
int  x509_time_string(s64 t, char *out);                    /* "2026-12-21 10:00:00 UTC" */

/* ---- revocation (revoke.c) -------------------------------------------------------- */
enum { REV_GOOD, REV_REVOKED, REV_UNKNOWN,      /* what the issuer says */
       REV_BAD = -1 };                          /* not a valid, current answer about this certificate */
typedef struct { s64 this_update, next_update, when; int reason; } rev_info;       /* next_update 0: not given; when, reason: of a revocation */
int  x509_ext(const x509 *c, const u8 *oid, size_t n, der_t *value);              /* an extension's contents, 0 found */
int  x509_ocsp_url(const x509 *c, char *out, size_t max);                         /* http://... of the certificate, 0 found */
int  x509_crl_url(const x509 *c, char *out, size_t max);
int  ocsp_request(const x509 *c, const x509 *issuer, u8 *out, size_t max);        /* the question (DER), its length or -1 */
int  ocsp_check(const u8 *der, size_t len, const x509 *c, const x509 *issuer, s64 now, rev_info *i);     /* REV_* */
int  crl_check(const u8 *der, size_t len, const x509 *c, const x509 *issuer, s64 now, rev_info *i);

/* ---- PEM and base64 ------------------------------------------------------------ */
int  base64_decode(const char *in, size_t len, u8 *out, size_t max);   /* length or -1 (whitespace ignored) */
int  base64_encode(const u8 *in, size_t len, char *out, size_t max, int line);   /* line: break every 64 */
/* next PEM block from *pos: label ("CERTIFICATE"...) and DER (caller frees *der) */
int  pem_next(const char *text, size_t len, size_t *pos, char *label, size_t lmax, u8 **der, size_t *dlen);

/* ---- private keys ---------------------------------------------------------------- */
typedef struct {
    int type;                             /* KEY_RSA or KEY_EC */
    int curve;
    u8 ec_priv[EC_MAX_BYTES], ec_pub[1 + 2 * EC_MAX_BYTES];
    rsa_key *rsa;
} tls_privkey;
int  privkey_parse(tls_privkey *k, const u8 *der, size_t len);   /* PKCS #8, PKCS #1 RSA, SEC 1 EC */
int  privkey_parse_pem(tls_privkey *k, const char *pem, size_t len);
void privkey_free(tls_privkey *k);

/* ---- store and path validation ------------------------------------------------------ */
typedef struct x509_store { x509 **certs; int n, cap; } x509_store;
void x509_store_init(x509_store *s);
void x509_store_free(x509_store *s);
int  x509_store_add(x509_store *s, const u8 *der, size_t len);   /* 0 added, 1 already there, -1 bad */
int  x509_store_add_pem(x509_store *s, const char *pem, size_t len);   /* certificates added */
const x509 *x509_store_find_der(const x509_store *s, const u8 *der, size_t len);

/* CERT_TRUST_* values of wincrypt.h, so crypt32 can pass them on unchanged */
#define X509_TRUST_NOT_TIME_VALID        0x00000001
#define X509_TRUST_REVOKED               0x00000004
#define X509_TRUST_NOT_SIGNATURE_VALID   0x00000008
#define X509_TRUST_NOT_VALID_FOR_USAGE   0x00000010
#define X509_TRUST_UNTRUSTED_ROOT        0x00000020
#define X509_TRUST_REVOCATION_UNKNOWN    0x00000040
#define X509_TRUST_CYCLIC                0x00000080
#define X509_TRUST_INVALID_EXTENSION     0x00000100
#define X509_TRUST_INVALID_BASIC_CONSTRAINTS 0x00000400
#define X509_TRUST_INVALID_NAME_CONSTRAINTS  0x00000800
#define X509_TRUST_PARTIAL_CHAIN         0x00010000

enum { X509_OK, X509_E_PARSE, X509_E_UNTRUSTED, X509_E_PARTIAL, X509_E_EXPIRED, X509_E_SIGNATURE,
       X509_E_BASIC_CONSTRAINTS, X509_E_USAGE, X509_E_NAME_CONSTRAINTS, X509_E_HOSTNAME, X509_E_EXTENSION, X509_E_REVOKED };
extern const char *x509_error_names[];

#define X509_MAX_CHAIN 10
typedef struct {
    const x509 *certs[X509_MAX_CHAIN];    /* leaf first; the last one is the trust anchor if trusted */
    int n;
    u32 status;                           /* X509_TRUST_* of the whole chain */
    u32 elem_status[X509_MAX_CHAIN];
    int trusted;                          /* the last certificate is in the trust store */
    int error;                            /* X509_E_* (the first problem; hostname last) */
} x509_chain;
#define X509_PURPOSE_SERVER 1
#define X509_PURPOSE_CLIENT 2
/* peer[0] = the end-entity certificate, then what else the peer sent (any order).
 * host NULL: no name check. now: seconds since 1970. Returns chain->error. */
int  x509_verify_chain(const x509_store *roots, x509 *const *peer, int npeer, const char *host,
                       s64 now, int purpose, x509_chain *chain);

#endif
