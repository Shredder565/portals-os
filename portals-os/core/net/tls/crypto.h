/*
 * crypto.h - the cryptographic primitives of Portals (core/net/tls), all
 * written for Portals: hashes (SHA-1, SHA-256, SHA-384, SHA-512), HMAC,
 * HKDF, the TLS 1.2 PRF, AES (128/192/256) with GCM, ChaCha20-Poly1305,
 * X25519, the NIST curves P-256 and P-384 (ECDH, ECDSA), big integers and
 * RSA (PKCS #1 v1.5 and PSS signatures, 1024..8192-bit moduli).
 *
 * Side channels (honest notes; see README in this folder):
 *   - AES: no lookup tables. The portable code computes the S-box as the
 *     GF(2^8) inverse with branch-free SWAR arithmetic on 8 bytes at a time;
 *     with AES-NI (CPUID) the rounds run on the AES instructions. GHASH is
 *     branch-free bit-serial, or PCLMULQDQ.
 *   - ChaCha20, Poly1305, X25519 (Montgomery ladder, conditional swaps),
 *     SHA-2/HMAC: no secret-dependent branches or memory indexes.
 *   - P-256/P-384: Montgomery field arithmetic with branch-free reductions;
 *     secret scalars (ECDH, ECDSA signing) use a fixed 4-bit window with a
 *     table read that touches every entry. Verification is variable time
 *     (public data). The point addition has a data-dependent branch only for
 *     the "same point" case, which cannot happen for scalars below the order.
 *   - RSA private key operations: CRT, fixed-window exponentiation with
 *     whole-table reads, Montgomery multiplication whose final subtraction is
 *     masked; base blinding. Verification is variable time.
 *   - Multiplication instructions (MUL, 64x64 -> 128) are assumed constant
 *     time, which holds on current x86-64 CPUs.
 * Not done: protection against fault attacks beyond verifying our own RSA
 *   signatures, power analysis, or the compiler turning masks into branches.
 */
#ifndef PORTALS_TLS_CRYPTO_H
#define PORTALS_TLS_CRYPTO_H
#include "port.h"

/* ---- hashes ------------------------------------------------------------ */
enum { HASH_NONE, HASH_SHA1, HASH_SHA256, HASH_SHA384, HASH_SHA512, HASH_COUNT };
typedef struct { u32 h[5]; u64 len; u8 buf[64]; } sha1_ctx;
typedef struct { u32 h[8]; u64 len; u8 buf[64]; } sha256_ctx;
typedef struct { u64 h[8]; u64 len; u8 buf[128]; } sha512_ctx;   /* also SHA-384 */
typedef union { sha1_ctx s1; sha256_ctx s256; sha512_ctx s512; } hash_state;
typedef struct hash_desc {
    int id;
    const char *name;
    u32 size, block;
    void (*init)(hash_state *s);
    void (*update)(hash_state *s, const void *data, size_t len);
    void (*final)(hash_state *s, u8 *out);
} hash_desc;
typedef struct { const hash_desc *h; hash_state s; } hash_ctx;
#define HASH_MAX 64
#define HASH_BLOCK_MAX 128

const hash_desc *hash_get(int id);
void hash_init(hash_ctx *c, const hash_desc *h);
void hash_update(hash_ctx *c, const void *data, size_t len);
void hash_final(hash_ctx *c, u8 *out);          /* the context is wiped */
void hash_peek(const hash_ctx *c, u8 *out);     /* digest so far; c unchanged */
void hash_once(const hash_desc *h, const void *data, size_t len, u8 *out);

void sha1_init(hash_state *s);   void sha1_update(hash_state *s, const void *d, size_t n);   void sha1_final(hash_state *s, u8 out[20]);
void sha256_init(hash_state *s); void sha256_update(hash_state *s, const void *d, size_t n); void sha256_final(hash_state *s, u8 out[32]);
void sha384_init(hash_state *s); void sha512_update(hash_state *s, const void *d, size_t n); void sha384_final(hash_state *s, u8 out[48]);
void sha512_init(hash_state *s); void sha512_final(hash_state *s, u8 out[64]);

/* HMAC, HKDF (RFC 5869), TLS 1.3 HKDF-Expand-Label, TLS 1.2 PRF (RFC 5246 5) */
typedef struct { const hash_desc *h; hash_state in, out; } hmac_ctx;
void hmac_init(hmac_ctx *c, const hash_desc *h, const void *key, size_t klen);
void hmac_update(hmac_ctx *c, const void *data, size_t len);
void hmac_final(hmac_ctx *c, u8 *out);
void hmac(const hash_desc *h, const void *key, size_t klen, const void *data, size_t len, u8 *out);
void hkdf_extract(const hash_desc *h, const void *salt, size_t slen, const void *ikm, size_t ilen, u8 *prk);
int  hkdf_expand(const hash_desc *h, const u8 *prk, const void *info, size_t ilen, u8 *out, size_t olen);
void hkdf_expand_label(const hash_desc *h, const u8 *secret, const char *label,
                       const void *ctx, size_t clen, u8 *out, size_t olen);
void tls12_prf(const hash_desc *h, const void *secret, size_t slen, const char *label,
               const void *seed, size_t seedlen, u8 *out, size_t olen);
int  pbkdf2(const hash_desc *h, const void *pw, size_t pwlen, const void *salt, size_t slen,
            u32 iterations, u8 *out, size_t olen);

/* ---- AES and GCM -------------------------------------------------------- */
typedef struct { u32 rk[60]; int rounds; u8 rkb[240]; } aes_key;   /* rkb: round keys as bytes (AES-NI) */
int  aes_setkey(aes_key *k, const u8 *key, size_t len);   /* 16, 24 or 32 bytes; 0 ok */
void aes_encrypt(const aes_key *k, const u8 in[16], u8 out[16]);
void aes_decrypt(const aes_key *k, const u8 in[16], u8 out[16]);
void aes_ctr32(const aes_key *k, u8 ctr[16], const u8 *in, u8 *out, size_t len);   /* 32-bit BE counter at ctr[12..15] */

typedef struct { aes_key aes; u64 hh, hl; } gcm_key;
int  gcm_setkey(gcm_key *g, const u8 *key, size_t len);
void gcm_seal(const gcm_key *g, const u8 *iv, size_t ivlen, const u8 *aad, size_t alen,
              const u8 *in, size_t len, u8 *out, u8 *tag, size_t taglen);
int  gcm_open(const gcm_key *g, const u8 *iv, size_t ivlen, const u8 *aad, size_t alen,
              const u8 *in, size_t len, u8 *out, const u8 *tag, size_t taglen);   /* 0 ok, -1 bad tag (out zeroed) */
/* streaming GCM (bcrypt chaining calls) */
typedef struct { const gcm_key *g; u8 j0[16], ctr[16], ks[16]; u64 yh, yl; u64 alen, clen; int ks_used, aad_done; u8 abuf[16]; int an; } gcm_stream;
void gcm_start(gcm_stream *s, const gcm_key *g, const u8 *iv, size_t ivlen);
void gcm_aad(gcm_stream *s, const u8 *aad, size_t len);
void gcm_crypt(gcm_stream *s, const u8 *in, u8 *out, size_t len, int encrypt);
void gcm_tag(gcm_stream *s, u8 tag[16]);

/* ---- ChaCha20-Poly1305 (RFC 8439) --------------------------------------- */
void chacha20_xor(const u8 key[32], const u8 nonce[12], u32 counter, const u8 *in, u8 *out, size_t len);
typedef struct { u32 r[5], h[5], pad[4]; u8 buf[16]; size_t n; } poly1305_ctx;
void poly1305_init(poly1305_ctx *c, const u8 key[32]);
void poly1305_update(poly1305_ctx *c, const u8 *m, size_t len);
void poly1305_final(poly1305_ctx *c, u8 tag[16]);
void chacha20poly1305_seal(const u8 key[32], const u8 nonce[12], const u8 *aad, size_t alen,
                           const u8 *in, size_t len, u8 *out, u8 tag[16]);
int  chacha20poly1305_open(const u8 key[32], const u8 nonce[12], const u8 *aad, size_t alen,
                           const u8 *in, size_t len, u8 *out, const u8 tag[16]);

/* ---- X25519 (RFC 7748) --------------------------------------------------- */
void x25519(u8 out[32], const u8 scalar[32], const u8 point[32]);
void x25519_base(u8 out[32], const u8 scalar[32]);
int  x25519_shared(u8 out[32], const u8 scalar[32], const u8 peer[32]);   /* -1 if the result is all zero */

/* ---- NIST P-256 / P-384 -------------------------------------------------- */
enum { EC_NONE, EC_P256, EC_P384 };
#define EC_MAX_BYTES 48
int  ec_size(int curve);                        /* field/order bytes: 32 or 48 */
int  ec_keygen(int curve, u8 *priv, u8 *pub);   /* pub: 04 || X || Y (1 + 2 * size bytes) */
int  ec_pubkey(int curve, const u8 *priv, u8 *pub);
int  ec_check_pub(int curve, const u8 *pub, size_t len);   /* 0 if a valid uncompressed point */
int  ec_ecdh(int curve, const u8 *priv, const u8 *peer, size_t plen, u8 *shared);   /* shared X; 0 ok */
/* ECDSA: hash = the message digest (any length; truncated to the order size) */
int  ecdsa_sign(int curve, const u8 *priv, const u8 *hash, size_t hlen, int hash_id, u8 *r, u8 *s);   /* RFC 6979 k */
int  ecdsa_verify(int curve, const u8 *pub, size_t plen, const u8 *hash, size_t hlen, const u8 *r, const u8 *s);   /* 0 = valid */
int  ecdsa_sig_to_der(const u8 *r, const u8 *s, int size, u8 *out);          /* length */
int  ecdsa_sig_from_der(const u8 *der, size_t len, int size, u8 *r, u8 *s);  /* 0 ok */

/* ---- big integers and RSA ------------------------------------------------- */
#define BN_MAX_LIMBS 130                         /* 8192 bits + room */
typedef struct { int n; u64 d[BN_MAX_LIMBS]; } bn;   /* little-endian limbs, n used */
void bn_from_bytes(bn *a, const u8 *p, size_t len);
int  bn_to_bytes(const bn *a, u8 *p, size_t len);   /* big-endian, left-padded; -1 if it does not fit */
int  bn_bits(const bn *a);
int  bn_cmp(const bn *a, const bn *b);

typedef struct {
    bn n, e;                                    /* public */
    bn d, p, q, dp, dq, qinv;                   /* private (p == 0: public key only) */
    int bytes;                                  /* modulus length in bytes */
} rsa_key;
int  rsa_public(const rsa_key *k, const u8 *in, u8 *out);     /* in^e mod n; k->bytes each */
int  rsa_private(const rsa_key *k, const u8 *in, u8 *out);    /* CRT, blinded, checked */
/* signatures: hash = digest made with hash_id */
int  rsa_pkcs1_verify(const rsa_key *k, int hash_id, const u8 *hash, const u8 *sig, size_t slen);   /* 0 = valid */
int  rsa_pkcs1_sign(const rsa_key *k, int hash_id, const u8 *hash, u8 *sig);
int  rsa_pss_verify(const rsa_key *k, int hash_id, const u8 *hash, const u8 *sig, size_t slen, int salt_len);   /* salt -1: hash length */
int  rsa_pss_sign(const rsa_key *k, int hash_id, const u8 *hash, u8 *sig);   /* salt = hash length */
int  rsa_complete_key(rsa_key *k);              /* fill dp/dq/qinv/bytes when only n,e,d,p,q are known */

/* small helpers shared by the library */
void mgf1_xor(const hash_desc *h, const u8 *seed, size_t slen, u8 *out, size_t olen);
int  digest_info(int hash_id, const u8 **prefix, size_t *plen);   /* DER DigestInfo prefix for PKCS #1 v1.5 */
extern int tls_cpu_override;

#endif
