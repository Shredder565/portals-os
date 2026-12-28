/*
 * bcrypt.c - bcrypt.dll (CNG) basics for programs that use the primitives
 * directly (part of portals.dll; the code is core/net/tls):
 *
 *   BCryptOpenAlgorithmProvider / CloseAlgorithmProvider: SHA1, SHA256, SHA384,
 *     SHA512 (+ BCRYPT_ALG_HANDLE_HMAC_FLAG), AES, RNG, ECDH_P256, ECDH_P384,
 *     ECDSA_P256, ECDSA_P384; the Windows 10 pseudo-handles (BCRYPT_SHA256_ALG_HANDLE...)
 *   BCryptGetProperty / SetProperty: ObjectLength, HashDigestLength, BlockLength,
 *     ChainingMode (ECB, CBC, GCM), AuthTagLength, KeyLengths, AlgorithmName
 *   BCryptCreateHash, HashData, FinishHash, DuplicateHash, DestroyHash, BCryptHash
 *   BCryptGenRandom (also BCRYPT_USE_SYSTEM_PREFERRED_RNG)
 *   BCryptGenerateSymmetricKey, Encrypt, Decrypt (ECB, CBC with BCRYPT_BLOCK_PADDING,
 *     GCM with BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO, chained calls too), DestroyKey
 *   BCryptGenerateKeyPair, FinalizeKeyPair, ExportKey / ImportKeyPair (ECCPUBLICBLOB,
 *     ECCPRIVATEBLOB), SecretAgreement, DeriveKey (TRUNCATE = raw secret, HASH),
 *     DestroySecret, SignHash / VerifySignature (ECDSA, r || s)
 *   BCryptDeriveKeyPBKDF2
 * Status codes are NTSTATUS values, as in Windows.
 */
#include "../../crypt32/user/w32int.h"

typedef s32 NTSTATUS;
#define STATUS_SUCCESS 0
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xC0000008)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000D)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023)
#define STATUS_DATA_ERROR ((NTSTATUS)0xC000003E)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xC0000206)
#define STATUS_NOT_FOUND ((NTSTATUS)0xC0000225)
#define STATUS_INVALID_SIGNATURE ((NTSTATUS)0xC000A000)
#define STATUS_AUTH_TAG_MISMATCH ((NTSTATUS)0xC000A002)

enum { A_HASH = 1, A_AES, A_RNG, A_ECDH, A_ECDSA };
enum { M_ECB = 1, M_CBC, M_GCM };
#define ALG_MAGIC 0x42414C47u
#define HASH_MAGIC 0x42485348u
#define KEY_MAGIC 0x424B4559u
#define SECRET_MAGIC 0x42534543u
typedef struct { u32 magic; int kind, hash, hmac, mode, curve; wchar name[24]; } alg_t;
typedef struct { u32 magic; const alg_t *alg; int hmac; hash_ctx h; hmac_ctx m; u8 *key; size_t klen; int own; } bhash_t;
typedef struct {
    u32 magic; const alg_t *alg; int mode;
    gcm_key gk;                                   /* AES: gk.aes is the key */
    u8 key[32]; int klen;
    gcm_stream gs; int chaining;                   /* GCM chained calls */
    int curve, has_priv, final;                    /* EC */
    u8 priv[EC_MAX_BYTES], pub[1 + 2 * EC_MAX_BYTES];
} bkey_t;
typedef struct { u32 magic; u8 z[EC_MAX_BYTES]; int len; } bsecret_t;

static alg_t pseudo[16];
static int wname_is(const wchar *w, const char *s) { return w && w_ieq(w, s); }

static const alg_t *get_alg(void *h)
{
    u64 v = (uptr)h;
    if (v && v < 0x400 && (v & 0xF) == 1) {     /* Windows 10 pseudo-handles */
        int i = (int)(v >> 4);
        static const struct { int kind, hash, hmac; } map[16] = {
            [3] = { A_HASH, HASH_SHA1, 0 }, [4] = { A_HASH, HASH_SHA256, 0 }, [5] = { A_HASH, HASH_SHA384, 0 }, [6] = { A_HASH, HASH_SHA512, 0 },
            [8] = { A_RNG, 0, 0 }, [10] = { A_HASH, HASH_SHA1, 1 }, [11] = { A_HASH, HASH_SHA256, 1 }, [12] = { A_HASH, HASH_SHA384, 1 },
            [13] = { A_HASH, HASH_SHA512, 1 } };
        if (i < 16 && map[i].kind) {
            alg_t *a = &pseudo[i];
            a->magic = ALG_MAGIC; a->kind = map[i].kind; a->hash = map[i].hash; a->hmac = map[i].hmac;
            return a;
        }
        return NULL;
    }
    const alg_t *a = h;
    return a && a->magic == ALG_MAGIC ? a : NULL;
}

static NTSTATUS WINAPI BCryptOpenAlgorithmProvider(void **out, const wchar *id, const wchar *impl, u32 flags)
{
    (void)impl;
    if (!out || !id) return STATUS_INVALID_PARAMETER;
    alg_t a;
    memset(&a, 0, sizeof a);
    a.magic = ALG_MAGIC;
    a.hmac = (flags & 0x8) != 0;                 /* BCRYPT_ALG_HANDLE_HMAC_FLAG */
    if (wname_is(id, "SHA1")) { a.kind = A_HASH; a.hash = HASH_SHA1; }
    else if (wname_is(id, "SHA256")) { a.kind = A_HASH; a.hash = HASH_SHA256; }
    else if (wname_is(id, "SHA384")) { a.kind = A_HASH; a.hash = HASH_SHA384; }
    else if (wname_is(id, "SHA512")) { a.kind = A_HASH; a.hash = HASH_SHA512; }
    else if (wname_is(id, "AES")) { a.kind = A_AES; a.mode = M_CBC; }
    else if (wname_is(id, "RNG") || wname_is(id, "FIPS186DSARNG") || wname_is(id, "DUALECRNG")) a.kind = A_RNG;
    else if (wname_is(id, "ECDH_P256")) { a.kind = A_ECDH; a.curve = EC_P256; }
    else if (wname_is(id, "ECDH_P384")) { a.kind = A_ECDH; a.curve = EC_P384; }
    else if (wname_is(id, "ECDSA_P256")) { a.kind = A_ECDSA; a.curve = EC_P256; }
    else if (wname_is(id, "ECDSA_P384")) { a.kind = A_ECDSA; a.curve = EC_P384; }
    else return STATUS_NOT_FOUND;
    for (int i = 0; id[i] && i < 23; i++) a.name[i] = id[i];
    alg_t *p = proc_alloc(sizeof *p);
    if (!p) return STATUS_NO_MEMORY;
    *p = a;
    *out = p;
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptCloseAlgorithmProvider(void *h, u32 flags)
{
    (void)flags;
    alg_t *a = h;
    if ((uptr)h < 0x400) return STATUS_SUCCESS;
    if (!a || a->magic != ALG_MAGIC) return STATUS_INVALID_HANDLE;
    a->magic = 0;
    proc_free(a);
    return STATUS_SUCCESS;
}

static NTSTATUS give(const void *src, u32 n, u8 *out, u32 cb, u32 *res)
{
    if (res) *res = n;
    if (!out) return STATUS_SUCCESS;
    if (cb < n) return STATUS_BUFFER_TOO_SMALL;
    memcpy(out, src, n);
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptGetProperty(void *h, const wchar *prop, u8 *out, u32 cb, u32 *res, u32 flags)
{
    (void)flags;
    const alg_t *a = get_alg(h);
    const bkey_t *k = NULL;
    const bhash_t *bh = NULL;
    if (!a) {
        k = h; bh = h;
        if (k && k->magic == KEY_MAGIC) a = k->alg;
        else if (bh && bh->magic == HASH_MAGIC) a = bh->alg;
        else return STATUS_INVALID_HANDLE;
    }
    u32 v;
    if (wname_is(prop, "ObjectLength")) { v = a->kind == A_HASH ? (u32)sizeof(bhash_t) : (u32)sizeof(bkey_t); return give(&v, 4, out, cb, res); }
    if (wname_is(prop, "HashDigestLength") && a->kind == A_HASH) { v = hash_get(a->hash)->size; return give(&v, 4, out, cb, res); }
    if (wname_is(prop, "HashBlockLength") && a->kind == A_HASH) { v = hash_get(a->hash)->block; return give(&v, 4, out, cb, res); }
    if (wname_is(prop, "BlockLength")) { v = a->kind == A_AES ? 16 : a->kind == A_HASH ? hash_get(a->hash)->block : 0; return give(&v, 4, out, cb, res); }
    if (wname_is(prop, "KeyLength") && k) { v = (u32)(k->alg->kind == A_AES ? k->klen * 8 : ec_size(k->curve) * 8); return give(&v, 4, out, cb, res); }
    if (wname_is(prop, "ChainingMode") && a->kind == A_AES) {
        int m = k ? k->mode : a->mode;
        const char *s = m == M_GCM ? "ChainingModeGCM" : m == M_ECB ? "ChainingModeECB" : "ChainingModeCBC";
        wchar w[24];
        int i = 0;
        for (; s[i]; i++) w[i] = (u8)s[i];
        w[i] = 0;
        return give(w, (u32)(i + 1) * 2, out, cb, res);
    }
    if (wname_is(prop, "AuthTagLength") && a->kind == A_AES) { u32 t[3] = { 12, 16, 1 }; return give(t, 12, out, cb, res); }
    if (wname_is(prop, "KeyLengths")) {
        u32 t[3] = { 128, 256, 64 };
        if (a->kind == A_ECDH || a->kind == A_ECDSA) { t[0] = t[1] = (u32)ec_size(a->curve) * 8; t[2] = 0; }
        return give(t, 12, out, cb, res);
    }
    if (wname_is(prop, "AlgorithmName")) return give(a->name, (u32)(w_len(a->name) + 1) * 2, out, cb, res);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS WINAPI BCryptSetProperty(void *h, const wchar *prop, const u8 *in, u32 cb, u32 flags)
{
    (void)flags; (void)cb;
    alg_t *a = (alg_t *)get_alg(h);
    bkey_t *k = h;
    int *mode = a && a->kind == A_AES && (uptr)h >= 0x400 ? &a->mode : (k && k->magic == KEY_MAGIC ? &k->mode : NULL);
    if (wname_is(prop, "ChainingMode") && mode) {
        const wchar *v = (const wchar *)in;
        if (wname_is(v, "ChainingModeGCM")) *mode = M_GCM;
        else if (wname_is(v, "ChainingModeCBC")) *mode = M_CBC;
        else if (wname_is(v, "ChainingModeECB")) *mode = M_ECB;
        else return STATUS_NOT_SUPPORTED;
        return STATUS_SUCCESS;
    }
    return a || (k && k->magic == KEY_MAGIC) ? STATUS_NOT_SUPPORTED : STATUS_INVALID_HANDLE;
}

/* ---- hashes ---------------------------------------------------------------------------------- */
static NTSTATUS WINAPI BCryptCreateHash(void *ha, void **out, u8 *obj, u32 objlen, const u8 *secret, u32 slen, u32 flags)
{
    (void)flags;
    const alg_t *a = get_alg(ha);
    if (!a || a->kind != A_HASH) return STATUS_INVALID_HANDLE;
    if (!out) return STATUS_INVALID_PARAMETER;
    bhash_t *h;
    int own = 0;
    if (obj && objlen >= sizeof(bhash_t)) h = (bhash_t *)obj;
    else if (obj) return STATUS_BUFFER_TOO_SMALL;
    else { h = proc_alloc(sizeof *h); own = 1; if (!h) return STATUS_NO_MEMORY; }
    memset(h, 0, sizeof *h);
    h->magic = HASH_MAGIC; h->alg = a; h->own = own;
    h->hmac = a->hmac || (secret && slen);
    const hash_desc *d = hash_get(a->hash);
    if (h->hmac) {
        h->key = proc_alloc(slen ? slen : 1);
        if (slen) memcpy(h->key, secret, slen);
        h->klen = slen;
        hmac_init(&h->m, d, secret, slen);
    } else hash_init(&h->h, d);
    *out = h;
    return STATUS_SUCCESS;
}
static bhash_t *get_hash(void *p) { bhash_t *h = p; return h && h->magic == HASH_MAGIC ? h : NULL; }
static NTSTATUS WINAPI BCryptHashData(void *p, const u8 *in, u32 n, u32 flags)
{
    (void)flags;
    bhash_t *h = get_hash(p);
    if (!h) return STATUS_INVALID_HANDLE;
    if (h->hmac) hmac_update(&h->m, in, n); else hash_update(&h->h, in, n);
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI BCryptFinishHash(void *p, u8 *out, u32 n, u32 flags)
{
    (void)flags;
    bhash_t *h = get_hash(p);
    if (!h) return STATUS_INVALID_HANDLE;
    const hash_desc *d = hash_get(h->alg->hash);
    if (n != d->size) return STATUS_INVALID_PARAMETER;
    if (h->hmac) { hmac_final(&h->m, out); hmac_init(&h->m, d, h->key, h->klen); }   /* reusable like Windows' BCRYPT_HASH_REUSABLE_FLAG */
    else { hash_final(&h->h, out); hash_init(&h->h, d); }
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI BCryptDuplicateHash(void *p, void **out, u8 *obj, u32 objlen, u32 flags)
{
    (void)flags;
    bhash_t *h = get_hash(p), *n;
    if (!h || !out) return STATUS_INVALID_HANDLE;
    int own = 0;
    if (obj && objlen >= sizeof *n) n = (bhash_t *)obj;
    else { n = proc_alloc(sizeof *n); own = 1; if (!n) return STATUS_NO_MEMORY; }
    *n = *h;
    n->own = own;
    if (h->key) { n->key = proc_alloc(h->klen ? h->klen : 1); memcpy(n->key, h->key, h->klen); }
    *out = n;
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI BCryptDestroyHash(void *p)
{
    bhash_t *h = get_hash(p);
    if (!h) return STATUS_INVALID_HANDLE;
    if (h->key) { tls_wipe(h->key, h->klen); proc_free(h->key); }
    int own = h->own;
    tls_wipe(h, sizeof *h);
    if (own) proc_free(h);
    return STATUS_SUCCESS;
}
static NTSTATUS WINAPI BCryptHash(void *ha, const u8 *secret, u32 slen, const u8 *in, u32 n, u8 *out, u32 olen)
{
    void *h;
    NTSTATUS s = BCryptCreateHash(ha, &h, NULL, 0, secret, slen, 0);
    if (s) return s;
    BCryptHashData(h, in, n, 0);
    s = BCryptFinishHash(h, out, olen, 0);
    BCryptDestroyHash(h);
    return s;
}

static NTSTATUS WINAPI BCryptGenRandom(void *ha, u8 *out, u32 n, u32 flags)
{
    if (!(flags & 2)) { const alg_t *a = get_alg(ha); if (!a || a->kind != A_RNG) return STATUS_INVALID_HANDLE; }
    if (!out && n) return STATUS_INVALID_PARAMETER;
    tls_random(out, n);
    return STATUS_SUCCESS;
}

/* ---- symmetric keys ------------------------------------------------------------------------------ */
static bkey_t *get_key(void *p) { bkey_t *k = p; return k && k->magic == KEY_MAGIC ? k : NULL; }

static NTSTATUS WINAPI BCryptGenerateSymmetricKey(void *ha, void **out, u8 *obj, u32 objlen, const u8 *secret, u32 slen, u32 flags)
{
    (void)obj; (void)objlen; (void)flags;
    const alg_t *a = get_alg(ha);
    if (!a || a->kind != A_AES) return STATUS_INVALID_HANDLE;
    if (!out || (slen != 16 && slen != 24 && slen != 32)) return STATUS_INVALID_PARAMETER;
    bkey_t *k = proc_alloc(sizeof *k);
    if (!k) return STATUS_NO_MEMORY;
    memset(k, 0, sizeof *k);
    k->magic = KEY_MAGIC; k->alg = a; k->mode = a->mode;
    memcpy(k->key, secret, slen); k->klen = (int)slen;
    gcm_setkey(&k->gk, secret, slen);
    *out = k;
    return STATUS_SUCCESS;
}

typedef struct {
    u32 cbSize, dwInfoVersion; u8 *pbNonce; u32 cbNonce; u8 *pbAuthData; u32 cbAuthData; u8 *pbTag; u32 cbTag;
    u8 *pbMacContext; u32 cbMacContext, cbAAD; u64 cbData; u32 dwFlags;
} AUTH_INFO;
#define BCRYPT_BLOCK_PADDING 1
#define BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG 1
#define BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG 2

static NTSTATUS crypt(int enc, void *hk, const u8 *in, u32 n, void *pad, u8 *iv, u32 ivlen, u8 *out, u32 cb, u32 *res, u32 flags)
{
    bkey_t *k = get_key(hk);
    if (!k || k->alg->kind != A_AES) return STATUS_INVALID_HANDLE;
    if (k->mode == M_GCM) {
        AUTH_INFO *ai = pad;
        if (!ai || !ai->pbNonce || !ai->pbTag) return STATUS_INVALID_PARAMETER;
        if (res) *res = n;
        if (!out) return STATUS_SUCCESS;
        if (cb < n) return STATUS_BUFFER_TOO_SMALL;
        int chain = (ai->dwFlags & BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG) != 0;
        if (!chain || !(ai->dwFlags & BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG)) {
            gcm_start(&k->gs, &k->gk, ai->pbNonce, ai->cbNonce);
            if (ai->pbAuthData) gcm_aad(&k->gs, ai->pbAuthData, ai->cbAuthData);
            ai->dwFlags |= chain ? BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG : 0;
        }
        gcm_crypt(&k->gs, in, out, n, enc);
        if (chain) return STATUS_SUCCESS;        /* the tag comes with the last call (without CHAIN_CALLS) */
        u8 tag[16];
        gcm_tag(&k->gs, tag);
        if (ai->cbTag < 12 || ai->cbTag > 16) return STATUS_INVALID_PARAMETER;
        if (enc) { memcpy(ai->pbTag, tag, ai->cbTag); return STATUS_SUCCESS; }
        if (!ct_memeq(tag, ai->pbTag, ai->cbTag)) { memset(out, 0, n); return STATUS_AUTH_TAG_MISMATCH; }
        return STATUS_SUCCESS;
    }
    int padding = (flags & BCRYPT_BLOCK_PADDING) != 0;
    u32 total = n;
    if (enc && padding) total = (n / 16 + 1) * 16;
    if (!padding && (n & 15)) return STATUS_INVALID_BUFFER_SIZE;
    if (!enc && (n & 15)) return STATUS_INVALID_BUFFER_SIZE;
    if (!out) { if (res) *res = total; return STATUS_SUCCESS; }
    if (k->mode == M_CBC && (!iv || ivlen != 16)) return STATUS_INVALID_PARAMETER;
    u8 *tmp = proc_alloc(total + 16);
    if (!tmp) return STATUS_NO_MEMORY;
    memcpy(tmp, in, n);
    if (enc && padding) memset(tmp + n, (int)(total - n), total - n);
    u8 chainv[16];
    if (k->mode == M_CBC) memcpy(chainv, iv, 16);
    for (u32 off = 0; off < total; off += 16) {
        u8 *b = tmp + off, save[16];
        if (enc) {
            if (k->mode == M_CBC) for (int i = 0; i < 16; i++) b[i] ^= chainv[i];
            aes_encrypt(&k->gk.aes, b, b);
            if (k->mode == M_CBC) memcpy(chainv, b, 16);
        } else {
            memcpy(save, b, 16);
            aes_decrypt(&k->gk.aes, b, b);
            if (k->mode == M_CBC) { for (int i = 0; i < 16; i++) b[i] ^= chainv[i]; memcpy(chainv, save, 16); }
        }
    }
    u32 outlen = total;
    if (!enc && padding) {
        u8 p = total ? tmp[total - 1] : 0;
        int bad = !p || p > 16;
        for (u32 i = 0; !bad && i < p; i++) if (tmp[total - 1 - i] != p) bad = 1;
        if (bad) { tls_wipe(tmp, total); proc_free(tmp); return STATUS_DATA_ERROR; }
        outlen = total - p;
    }
    NTSTATUS s = STATUS_SUCCESS;
    if (cb < outlen) s = STATUS_BUFFER_TOO_SMALL;
    else { memcpy(out, tmp, outlen); if (k->mode == M_CBC) memcpy(iv, chainv, 16); }
    if (res) *res = outlen;
    tls_wipe(tmp, total + 16);
    proc_free(tmp);
    return s;
}
static NTSTATUS WINAPI BCryptEncrypt(void *k, const u8 *in, u32 n, void *pad, u8 *iv, u32 ivl, u8 *out, u32 cb, u32 *res, u32 f) { return crypt(1, k, in, n, pad, iv, ivl, out, cb, res, f); }
static NTSTATUS WINAPI BCryptDecrypt(void *k, const u8 *in, u32 n, void *pad, u8 *iv, u32 ivl, u8 *out, u32 cb, u32 *res, u32 f) { return crypt(0, k, in, n, pad, iv, ivl, out, cb, res, f); }

static NTSTATUS WINAPI BCryptDestroyKey(void *hk)
{
    bkey_t *k = get_key(hk);
    if (!k) return STATUS_INVALID_HANDLE;
    tls_wipe(k, sizeof *k);
    proc_free(k);
    return STATUS_SUCCESS;
}

/* ---- elliptic curves -------------------------------------------------------------------------------- */
#define ECDH_PUB_P256 0x314B4345u
#define ECDH_PRV_P256 0x324B4345u
#define ECDH_PUB_P384 0x334B4345u
#define ECDH_PRV_P384 0x344B4345u
#define ECDSA_PUB_P256 0x31534345u
#define ECDSA_PRV_P256 0x32534345u
#define ECDSA_PUB_P384 0x33534345u
#define ECDSA_PRV_P384 0x34534345u

static u32 blob_magic(const bkey_t *k, int priv)
{
    int dh = k->alg->kind == A_ECDH, p256 = k->curve == EC_P256;
    if (dh) return p256 ? (priv ? ECDH_PRV_P256 : ECDH_PUB_P256) : (priv ? ECDH_PRV_P384 : ECDH_PUB_P384);
    return p256 ? (priv ? ECDSA_PRV_P256 : ECDSA_PUB_P256) : (priv ? ECDSA_PRV_P384 : ECDSA_PUB_P384);
}

static NTSTATUS WINAPI BCryptGenerateKeyPair(void *ha, void **out, u32 bits, u32 flags)
{
    (void)flags;
    const alg_t *a = get_alg(ha);
    if (!a || (a->kind != A_ECDH && a->kind != A_ECDSA)) return STATUS_INVALID_HANDLE;
    if (!out || (bits && bits != (u32)ec_size(a->curve) * 8)) return STATUS_INVALID_PARAMETER;
    bkey_t *k = proc_alloc(sizeof *k);
    if (!k) return STATUS_NO_MEMORY;
    memset(k, 0, sizeof *k);
    k->magic = KEY_MAGIC; k->alg = a; k->curve = a->curve;
    *out = k;
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptFinalizeKeyPair(void *hk, u32 flags)
{
    (void)flags;
    bkey_t *k = get_key(hk);
    if (!k || !k->curve) return STATUS_INVALID_HANDLE;
    if (ec_keygen(k->curve, k->priv, k->pub)) return STATUS_INVALID_PARAMETER;
    k->has_priv = 1; k->final = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptExportKey(void *hk, void *exp, const wchar *type, u8 *out, u32 cb, u32 *res, u32 flags)
{
    (void)exp; (void)flags;
    bkey_t *k = get_key(hk);
    if (!k) return STATUS_INVALID_HANDLE;
    if (k->curve) {
        int priv = wname_is(type, "ECCPRIVATEBLOB");
        if (!priv && !wname_is(type, "ECCPUBLICBLOB")) return STATUS_NOT_SUPPORTED;
        if (priv && !k->has_priv) return STATUS_INVALID_PARAMETER;
        u32 sz = (u32)ec_size(k->curve), n = 8 + sz * (priv ? 3 : 2);
        if (res) *res = n;
        if (!out) return STATUS_SUCCESS;
        if (cb < n) return STATUS_BUFFER_TOO_SMALL;
        st32le(out, blob_magic(k, priv)); st32le(out + 4, sz);
        memcpy(out + 8, k->pub + 1, sz * 2);
        if (priv) memcpy(out + 8 + 2 * sz, k->priv, sz);
        return STATUS_SUCCESS;
    }
    if (wname_is(type, "KeyDataBlob")) {         /* BCRYPT_KEY_DATA_BLOB_HEADER { magic 'KDBM', version 1, cbKeyData } + key */
        u32 n = 12 + (u32)k->klen;
        if (res) *res = n;
        if (!out) return STATUS_SUCCESS;
        if (cb < n) return STATUS_BUFFER_TOO_SMALL;
        st32le(out, 0x4d42444b); st32le(out + 4, 1); st32le(out + 8, (u32)k->klen);
        memcpy(out + 12, k->key, (size_t)k->klen);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS WINAPI BCryptImportKeyPair(void *ha, void *imp, const wchar *type, void **out, const u8 *in, u32 n, u32 flags)
{
    (void)imp; (void)flags;
    const alg_t *a = get_alg(ha);
    if (!a || !a->curve) return STATUS_INVALID_HANDLE;
    int priv = wname_is(type, "ECCPRIVATEBLOB");
    if (!priv && !wname_is(type, "ECCPUBLICBLOB")) return STATUS_NOT_SUPPORTED;
    u32 sz = (u32)ec_size(a->curve);
    if (!in || n < 8 || ld32le(in + 4) != sz || n < 8 + sz * (priv ? 3 : 2)) return STATUS_INVALID_PARAMETER;
    bkey_t *k = proc_alloc(sizeof *k);
    if (!k) return STATUS_NO_MEMORY;
    memset(k, 0, sizeof *k);
    k->magic = KEY_MAGIC; k->alg = a; k->curve = a->curve; k->final = 1;
    k->pub[0] = 4;
    memcpy(k->pub + 1, in + 8, sz * 2);
    if (ld32le(in) != blob_magic(k, priv) || ec_check_pub(k->curve, k->pub, 1 + 2 * sz)) { proc_free(k); return STATUS_INVALID_PARAMETER; }
    if (priv) {
        memcpy(k->priv, in + 8 + 2 * sz, sz);
        k->has_priv = 1;
        u8 chk[1 + 2 * EC_MAX_BYTES];
        if (ec_pubkey(k->curve, k->priv, chk) || memcmp(chk, k->pub, 1 + 2 * sz)) { tls_wipe(k, sizeof *k); proc_free(k); return STATUS_INVALID_PARAMETER; }
    }
    *out = k;
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptImportKey(void *ha, void *imp, const wchar *type, void **out, u8 *obj, u32 objlen, const u8 *in, u32 n, u32 flags)
{
    (void)imp; (void)obj; (void)objlen;
    if (!wname_is(type, "KeyDataBlob") || !in || n < 12 || ld32le(in) != 0x4d42444b || 12 + ld32le(in + 8) > n) return STATUS_INVALID_PARAMETER;
    return BCryptGenerateSymmetricKey(ha, out, NULL, 0, in + 12, ld32le(in + 8), flags);
}

static NTSTATUS WINAPI BCryptSecretAgreement(void *hpriv, void *hpub, void **out, u32 flags)
{
    (void)flags;
    bkey_t *a = get_key(hpriv), *b = get_key(hpub);
    if (!a || !b || !a->has_priv || a->curve != b->curve || a->alg->kind != A_ECDH) return STATUS_INVALID_HANDLE;
    bsecret_t *s = proc_alloc(sizeof *s);
    if (!s) return STATUS_NO_MEMORY;
    s->magic = SECRET_MAGIC;
    s->len = ec_size(a->curve);
    if (ec_ecdh(a->curve, a->priv, b->pub, (size_t)(1 + 2 * s->len), s->z)) { proc_free(s); return STATUS_INVALID_PARAMETER; }
    *out = s;
    return STATUS_SUCCESS;
}

typedef struct { u32 cbBuffer, BufferType; void *pvBuffer; } BCBUF;
typedef struct { u32 ulVersion, cBuffers; BCBUF *pBuffers; } BCBUFDESC;
static NTSTATUS WINAPI BCryptDeriveKey(void *hs, const wchar *kdf, BCBUFDESC *params, u8 *out, u32 cb, u32 *res, u32 flags)
{
    (void)flags;
    bsecret_t *s = hs;
    if (!s || s->magic != SECRET_MAGIC) return STATUS_INVALID_HANDLE;
    if (wname_is(kdf, "TRUNCATE")) {              /* the raw secret, little-endian like Windows */
        if (res) *res = (u32)s->len;
        if (!out) return STATUS_SUCCESS;
        if (cb < (u32)s->len) return STATUS_BUFFER_TOO_SMALL;
        for (int i = 0; i < s->len; i++) out[i] = s->z[s->len - 1 - i];
        return STATUS_SUCCESS;
    }
    if (wname_is(kdf, "HASH") || wname_is(kdf, "HMAC")) {
        const hash_desc *h = hash_get(HASH_SHA1);
        const u8 *prepend = NULL, *append = NULL;
        u32 pl = 0, al = 0;
        for (u32 i = 0; params && i < params->cBuffers; i++) {
            BCBUF *b = &params->pBuffers[i];
            if (b->BufferType == 0) {             /* KDF_HASH_ALGORITHM */
                const wchar *n = b->pvBuffer;
                h = wname_is(n, "SHA256") ? hash_get(HASH_SHA256) : wname_is(n, "SHA384") ? hash_get(HASH_SHA384) :
                    wname_is(n, "SHA512") ? hash_get(HASH_SHA512) : h;
            } else if (b->BufferType == 2) { prepend = b->pvBuffer; pl = b->cbBuffer; }   /* KDF_SECRET_PREPEND */
            else if (b->BufferType == 3) { append = b->pvBuffer; al = b->cbBuffer; }     /* KDF_SECRET_APPEND */
        }
        if (res) *res = h->size;
        if (!out) return STATUS_SUCCESS;
        if (cb < h->size) return STATUS_BUFFER_TOO_SMALL;
        hash_ctx c;
        hash_init(&c, h);
        if (prepend) hash_update(&c, prepend, pl);
        hash_update(&c, s->z, (size_t)s->len);
        if (append) hash_update(&c, append, al);
        hash_final(&c, out);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS WINAPI BCryptDestroySecret(void *hs)
{
    bsecret_t *s = hs;
    if (!s || s->magic != SECRET_MAGIC) return STATUS_INVALID_HANDLE;
    tls_wipe(s, sizeof *s);
    proc_free(s);
    return STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptSignHash(void *hk, void *pad, const u8 *hash, u32 hl, u8 *out, u32 cb, u32 *res, u32 flags)
{
    (void)pad; (void)flags;
    bkey_t *k = get_key(hk);
    if (!k || !k->curve || !k->has_priv) return STATUS_INVALID_HANDLE;
    u32 sz = (u32)ec_size(k->curve);
    if (res) *res = 2 * sz;
    if (!out) return STATUS_SUCCESS;
    if (cb < 2 * sz) return STATUS_BUFFER_TOO_SMALL;
    int hid = hl == 32 ? HASH_SHA256 : hl == 48 ? HASH_SHA384 : hl == 64 ? HASH_SHA512 : HASH_SHA256;
    return ecdsa_sign(k->curve, k->priv, hash, hl, hid, out, out + sz) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
}
static NTSTATUS WINAPI BCryptVerifySignature(void *hk, void *pad, const u8 *hash, u32 hl, const u8 *sig, u32 sl, u32 flags)
{
    (void)pad; (void)flags;
    bkey_t *k = get_key(hk);
    if (!k || !k->curve) return STATUS_INVALID_HANDLE;
    u32 sz = (u32)ec_size(k->curve);
    if (sl != 2 * sz) return STATUS_INVALID_SIGNATURE;
    return ecdsa_verify(k->curve, k->pub, 1 + 2 * sz, hash, hl, sig, sig + sz) ? STATUS_INVALID_SIGNATURE : STATUS_SUCCESS;
}

static NTSTATUS WINAPI BCryptDeriveKeyPBKDF2(void *hprf, const u8 *pw, u32 pwl, const u8 *salt, u32 sl, u64 iter, u8 *out, u32 ol, u32 flags)
{
    (void)flags;
    const alg_t *a = get_alg(hprf);
    if (!a || a->kind != A_HASH) return STATUS_INVALID_HANDLE;
    if (!iter || iter > 0xFFFFFFFFull || !out) return STATUS_INVALID_PARAMETER;
    return pbkdf2(hash_get(a->hash), pw, pwl, salt, sl, (u32)iter, out, ol) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
}

#define E(n) { #n, (void *)n }
static const export_t bcrypt_exports[] = {
    E(BCryptOpenAlgorithmProvider), E(BCryptCloseAlgorithmProvider), E(BCryptGetProperty), E(BCryptSetProperty),
    E(BCryptCreateHash), E(BCryptHashData), E(BCryptFinishHash), E(BCryptDuplicateHash), E(BCryptDestroyHash), E(BCryptHash),
    E(BCryptGenRandom), E(BCryptGenerateSymmetricKey), E(BCryptEncrypt), E(BCryptDecrypt), E(BCryptDestroyKey),
    E(BCryptGenerateKeyPair), E(BCryptFinalizeKeyPair), E(BCryptExportKey), E(BCryptImportKeyPair), E(BCryptImportKey),
    E(BCryptSecretAgreement), E(BCryptDeriveKey), E(BCryptDestroySecret), E(BCryptSignHash), E(BCryptVerifySignature),
    E(BCryptDeriveKeyPBKDF2),
    { NULL, NULL }
};
USER_DLL(bcrypt, "bcrypt.dll", bcrypt_exports);
/* bcryptprimitives.dll: ProcessPrng (Rust's standard library and others) */
static BOOL WINAPI ProcessPrng(u8 *out, size_t n) { tls_random(out, n); return TRUE; }
static const export_t prim_exports[] = { E(ProcessPrng), { NULL, NULL } };
USER_DLL(bcryptprimitives, "bcryptprimitives.dll", prim_exports);
USER_DLL(ncrypt_bcrypt, "ncrypt.dll", bcrypt_exports);          /* Windows' ncrypt.dll has these, too, and MinGW's import library takes them from there */
