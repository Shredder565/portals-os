/*
 * crypt32.c - crypt32.dll basics for TLS programs (part of portals.dll):
 *
 *   certificate contexts  CertCreateCertificateContext, CertDuplicate/Free-
 *                         CertificateContext, CertGetCertificateContextProperty
 *                         (SHA-1 / SHA-256 hash, key identifier), CertVerifyTimeValidity,
 *                         CertCompareCertificate(Name)
 *   stores                CertOpenStore (memory, system: ROOT, CA, MY...), CertOpenSystemStoreA/W,
 *                         CertCloseStore, CertEnumCertificatesInStore, CertFindCertificateInStore,
 *                         CertAddEncodedCertificateToStore, CertAddCertificateContextToStore,
 *                         CertDeleteCertificateFromStore
 *   names                 CertGetNameStringA/W, CertNameToStrA/W
 *   chains                CertGetCertificateChain, CertFreeCertificateChain,
 *                         CertVerifyCertificateChainPolicy (BASE, SSL), chain engines (default only)
 *   encoding              CryptStringToBinaryA/W, CryptBinaryToStringA/W (base64, PEM headers, hex)
 *
 * Trust anchors ("Root"): C:\PORTALS\SYSTEM\certs.pem (Mozilla's CA list, shipped
 * with Portals) plus the registry stores HKLM\SOFTWARE\Microsoft\SystemCertificates\
 * {ROOT,AuthRoot}\Certificates\<SHA-1>\Blob and HKCU\...\Root (Windows' layout and
 * blob format: serialized properties, the certificate is property 32). Adding to a
 * ROOT store writes there (certutil.exe -addstore root file.cer does).
 * Path validation itself is net/tls/x509.c. Revocation (OCSP, CRLs) is asked for
 * with the flags of CertGetCertificateChain and by CertVerifyRevocation.
 *
 * Private keys: PFXImportCertStore (net/tls/pkcs12.c), CERT_KEY_PROV_INFO in the MY
 * stores, CryptAcquireCertificatePrivateKey, CryptFindCertificateKeyProvInfo; the
 * keys themselves are in keys.c, in files only their user can read. With
 * PKCS12_NO_PERSIST_KEY a key lives as long as its certificate context.
 */
#include "keys.h"
#include "../../../net/tls/pkcs12.h"
int rev_lookup(const x509 *c, const x509 *issuer, int timeout_ms, rev_info *i);        /* net/http/revfetch.c */

#define X509_ASN_ENCODING 1
#define PKCS_7_ASN_ENCODING 0x10000

/* ---- Windows structures (x64 layout) ------------------------------------------------- */
typedef struct { DWORD cbData; u8 *pbData; } BLOB;
typedef struct { char *pszObjId; BLOB Parameters; } ALGID_T;
typedef struct { DWORD cbData; u8 *pbData; DWORD cUnusedBits; } BITBLOB;
typedef struct { DWORD lo, hi; } FILETIME_T;
typedef struct { char *pszObjId; BOOL fCritical; BLOB Value; } CERT_EXTENSION;
typedef struct {
    DWORD dwVersion; BLOB SerialNumber; ALGID_T SignatureAlgorithm; BLOB Issuer;
    FILETIME_T NotBefore, NotAfter; BLOB Subject;
    struct { ALGID_T Algorithm; BITBLOB PublicKey; } SubjectPublicKeyInfo;
    BITBLOB IssuerUniqueId, SubjectUniqueId;
    DWORD cExtension; CERT_EXTENSION *rgExtension;
} CERT_INFO;
typedef struct { DWORD dwCertEncodingType; u8 *pbCertEncoded; DWORD cbCertEncoded; CERT_INFO *pCertInfo; void *hCertStore; } CERT_CONTEXT;

typedef struct store store;
#define CTX_MAGIC 0x43455254u
typedef struct cctx {
    CERT_CONTEXT pub;                    /* first: PCCERT_CONTEXT points here */
    CERT_INFO info;
    u32 magic;
    volatile int refs;
    x509 *x;
    u8 *serial_le;
    CERT_EXTENSION *exts;
    char *strings;
    x509 *extra[X509_MAX_CHAIN]; int nextra;
    struct cprop *props;                 /* CertSetCertificateContextProperty (and what a store or a PFX file brought) */
} cctx;
typedef struct cprop { struct cprop *next; DWORD id, len; u8 data[]; } cprop;

static void crypt_log(const char *fmt, ...)
{
    char b[240];
    va_list ap;
    va_start(ap, fmt);
    int n = fmt_vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 3) n = (int)sizeof b - 3;
    b[n] = '\n'; b[n + 1] = 0;
    sys_debug(b);
}
void crypt32_log(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    fmt_vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    crypt_log("%s", b);
}

static u64 unix_to_ft(s64 t) { return (u64)(t + 11644473600ll) * 10000000ull; }
static s64 ft_to_unix(u64 ft) { return (s64)(ft / 10000000ull) - 11644473600ll; }

/* ---- OIDs as text ----------------------------------------------------------------------- */
static int oid_text(const u8 *p, size_t n, char *out, size_t max)
{
    size_t pos = 0;
    u64 v = 0;
    int first = 1;
    for (size_t i = 0; i < n; i++) {
        v = (v << 7) | (p[i] & 0x7F);
        if (p[i] & 0x80) continue;
        char t[48];
        int k;
        if (first) {
            u64 a = v < 40 ? 0 : v < 80 ? 1 : 2;
            k = fmt_snprintf(t, sizeof t, "%llu.%llu", a, v - a * 40);
            first = 0;
        } else k = fmt_snprintf(t, sizeof t, ".%llu", v);
        if (pos + (size_t)k + 1 > max) return -1;
        memcpy(out + pos, t, (size_t)k + 1);
        pos += (size_t)k;
        v = 0;
    }
    return (int)pos;
}

/* ---- certificate contexts ------------------------------------------------------------- */
static cctx *as_ctx(const void *p)
{
    cctx *c = (cctx *)p;
    return c && c->magic == CTX_MAGIC ? c : NULL;
}

static void ctx_fill(cctx *c)
{
    x509 *x = c->x;
    CERT_INFO *i = &c->info;
    c->pub.dwCertEncodingType = X509_ASN_ENCODING;
    c->pub.pbCertEncoded = x->der;
    c->pub.cbCertEncoded = (DWORD)x->len;
    c->pub.pCertInfo = i;
    i->dwVersion = (DWORD)(x->version - 1);
    c->serial_le = proc_alloc(x->serial.n + 1);
    for (size_t k = 0; k < x->serial.n; k++) c->serial_le[k] = x->serial.p[x->serial.n - 1 - k];
    i->SerialNumber.cbData = (DWORD)x->serial.n; i->SerialNumber.pbData = c->serial_le;
    i->Issuer.cbData = (DWORD)x->issuer.n; i->Issuer.pbData = (u8 *)x->issuer.p;
    i->Subject.cbData = (DWORD)x->subject.n; i->Subject.pbData = (u8 *)x->subject.p;
    u64 nb = unix_to_ft(x->not_before), na = unix_to_ft(x->not_after);
    i->NotBefore.lo = (DWORD)nb; i->NotBefore.hi = (DWORD)(nb >> 32);
    i->NotAfter.lo = (DWORD)na; i->NotAfter.hi = (DWORD)(na >> 32);
    /* algorithm OIDs, the public key, the extensions (text OIDs in one string area) */
    size_t cap = 4096, used = 0;
    c->strings = proc_alloc(cap);
    der_t a = x->sig_alg_der, seq, oid;
    if (!der_expect(&a, 0x30, &seq) && !der_expect(&seq, 0x06, &oid)) {
        int k = oid_text(oid.p, oid.n, c->strings + used, cap - used);
        if (k >= 0) { i->SignatureAlgorithm.pszObjId = c->strings + used; used += (size_t)k + 1; }
        i->SignatureAlgorithm.Parameters.cbData = (DWORD)seq.n; i->SignatureAlgorithm.Parameters.pbData = (u8 *)seq.p;
    }
    der_t sp = x->spki, sseq, alg, aoid, bits;
    if (!der_expect(&sp, 0x30, &sseq) && !der_expect(&sseq, 0x30, &alg) && !der_expect(&alg, 0x06, &aoid)) {
        int k = oid_text(aoid.p, aoid.n, c->strings + used, cap - used);
        if (k >= 0) { i->SubjectPublicKeyInfo.Algorithm.pszObjId = c->strings + used; used += (size_t)k + 1; }
        i->SubjectPublicKeyInfo.Algorithm.Parameters.cbData = (DWORD)alg.n;
        i->SubjectPublicKeyInfo.Algorithm.Parameters.pbData = (u8 *)alg.p;
        if (!der_expect(&sseq, 0x03, &bits) && bits.n) {
            i->SubjectPublicKeyInfo.PublicKey.cbData = (DWORD)bits.n - 1;
            i->SubjectPublicKeyInfo.PublicKey.pbData = (u8 *)bits.p + 1;
            i->SubjectPublicKeyInfo.PublicKey.cUnusedBits = bits.p[0];
        }
    }
    /* extensions: walk the TBS again */
    der_t tbs = x->tbs, t, v;
    u8 tag;
    int count = 0;
    if (!der_expect(&tbs, 0x30, &t)) {
        while (!der_read(&t, &tag, &v, NULL)) {
            if (tag != 0xA3) continue;
            der_t exts, e;
            if (der_expect(&v, 0x30, &exts)) break;
            der_t probe = exts;
            while (!der_expect(&probe, 0x30, &e)) count++;
            c->exts = proc_alloc(sizeof(CERT_EXTENSION) * (size_t)(count ? count : 1));
            memset(c->exts, 0, sizeof(CERT_EXTENSION) * (size_t)(count ? count : 1));
            int n = 0;
            while (n < count && !der_expect(&exts, 0x30, &e)) {
                der_t eo, crit, val;
                if (der_expect(&e, 0x06, &eo)) break;
                c->exts[n].fCritical = !der_expect(&e, 0x01, &crit) && crit.n == 1 && crit.p[0];
                if (der_expect(&e, 0x04, &val)) break;
                int k = oid_text(eo.p, eo.n, c->strings + used, cap - used);
                if (k >= 0) { c->exts[n].pszObjId = c->strings + used; used += (size_t)k + 1; }
                c->exts[n].Value.cbData = (DWORD)val.n; c->exts[n].Value.pbData = (u8 *)val.p;
                n++;
            }
            i->cExtension = (DWORD)n; i->rgExtension = c->exts;
        }
    }
}

static cctx *ctx_from_x509(x509 *x)          /* takes ownership of x */
{
    cctx *c = proc_alloc(sizeof *c);
    if (!c) { x509_delete(x); return NULL; }
    memset(c, 0, sizeof *c);
    c->magic = CTX_MAGIC;
    c->refs = 1;
    c->x = x;
    ctx_fill(c);
    return c;
}

const void *crypt32_ctx_new(const u8 *der, size_t len)
{
    x509 *x = x509_new(der, len);
    return x ? ctx_from_x509(x) : NULL;
}
const x509 *crypt32_ctx_x509(const void *p) { cctx *c = as_ctx(p); return c ? c->x : NULL; }
void crypt32_ctx_add_extra(const void *p, x509 *const *chain, int n)
{
    cctx *c = as_ctx(p);
    if (!c) return;
    for (int i = 0; i < n && c->nextra < X509_MAX_CHAIN; i++) {
        x509 *x = x509_new(chain[i]->der, chain[i]->len);
        if (x) c->extra[c->nextra++] = x;
    }
}

static const void *WINAPI CertDuplicateCertificateContext(const void *p)
{
    cctx *c = as_ctx(p);
    if (c) __atomic_add_fetch(&c->refs, 1, __ATOMIC_SEQ_CST);
    return p;
}

static BOOL WINAPI CertFreeCertificateContext(const void *p)
{
    cctx *c = as_ctx(p);
    if (!c) return TRUE;
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_SEQ_CST) > 0) return TRUE;
    c->magic = 0;
    x509_delete(c->x);
    for (int i = 0; i < c->nextra; i++) x509_delete(c->extra[i]);
    for (cprop *q = c->props, *n; q; q = n) { n = q->next; tls_wipe(q->data, q->len); proc_free(q); }
    proc_free(c->serial_le); proc_free(c->exts); proc_free(c->strings);
    proc_free(c);
    return TRUE;
}

static const void *WINAPI CertCreateCertificateContext(DWORD enc, const u8 *der, DWORD len)
{
    (void)enc;
    const void *c = der ? crypt32_ctx_new(der, len) : NULL;
    if (!c) w32_set_error(0x8009310B);           /* CRYPT_E_ASN1_BADTAG */
    return c;
}

#define CERT_KEY_PROV_INFO_PROP_ID 2
#define CERT_SHA1_HASH_PROP_ID 3
#define CERT_MD5_HASH_PROP_ID 4
#define CERT_FRIENDLY_NAME_PROP_ID 11
#define CERT_KEY_IDENTIFIER_PROP_ID 20
#define CERT_SUBJECT_PUBLIC_KEY_MD5_HASH_PROP_ID 25
#define CERT_SHA256_HASH_PROP_ID 107
static BOOL give_bytes(const void *src, DWORD n, void *out, DWORD *len)
{
    if (!len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!out) { *len = n; return TRUE; }
    if (*len < n) { *len = n; w32_set_error(ERROR_MORE_DATA); return FALSE; }
    memcpy(out, src, n);
    *len = n;
    return TRUE;
}
static cprop *prop_find(cctx *c, DWORD id) { for (cprop *q = c->props; q; q = q->next) if (q->id == id) return q; return NULL; }
static int prop_set(cctx *c, DWORD id, const void *d, DWORD len)      /* d NULL: remove it */
{
    for (cprop **q = &c->props; *q; q = &(*q)->next) if ((*q)->id == id) { cprop *o = *q; *q = o->next; tls_wipe(o->data, o->len); proc_free(o); break; }
    if (!d) return 0;
    cprop *n = proc_alloc(sizeof *n + len);
    if (!n) return -1;
    n->id = id; n->len = len; memcpy(n->data, d, len);
    n->next = c->props; c->props = n;
    return 0;
}
/* the private key: in the clear with the context (never shown, never written), or the name of a stored one */
#define PROP_KEY_DER 0xFFFF0001u
typedef struct { wchar *pwszContainerName, *pwszProvName; DWORD dwProvType, dwFlags, cProvParam; void *rgProvParam; DWORD dwKeySpec; } KEY_PROV_INFO;
static const char ksp_name[] = "Microsoft Software Key Storage Provider";
static BOOL give_key_info(const cprop *q, void *out, DWORD *len)      /* the property keeps the container's name alone */
{
    DWORD pn = sizeof ksp_name * 2, n = sizeof(KEY_PROV_INFO) + q->len + pn;
    if (!len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!out) { *len = n; return TRUE; }
    if (*len < n) { *len = n; w32_set_error(ERROR_MORE_DATA); return FALSE; }
    KEY_PROV_INFO *k = out;
    memset(k, 0, sizeof *k);
    k->pwszContainerName = (wchar *)(k + 1);
    k->pwszProvName = (wchar *)((u8 *)(k + 1) + q->len);
    memcpy(k->pwszContainerName, q->data, q->len);
    for (size_t i = 0; i < sizeof ksp_name; i++) k->pwszProvName[i] = (u8)ksp_name[i];
    *len = n;
    return TRUE;
}
static DWORD WINAPI CertEnumCertificateContextProperties(const void *p, DWORD prev)
{
    cctx *c = as_ctx(p);
    DWORD best = 0;
    for (cprop *q = c ? c->props : NULL; q; q = q->next) if (q->id > prev && q->id != PROP_KEY_DER && (!best || q->id < best)) best = q->id;
    return best;
}
static BOOL WINAPI CertGetCertificateContextProperty(const void *p, DWORD id, void *out, DWORD *len)
{
    cctx *c = as_ctx(p);
    if (!c) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    switch (id) {
    case CERT_SHA1_HASH_PROP_ID: return give_bytes(c->x->sha1, 20, out, len);
    case CERT_SHA256_HASH_PROP_ID: return give_bytes(c->x->sha256, 32, out, len);
    case CERT_KEY_IDENTIFIER_PROP_ID:
        if (c->x->ski.n) return give_bytes(c->x->ski.p, (DWORD)c->x->ski.n, out, len);
        break;
    }
    cprop *q = id == PROP_KEY_DER ? NULL : prop_find(c, id);
    if (q && id == CERT_KEY_PROV_INFO_PROP_ID) return give_key_info(q, out, len);
    if (q) return give_bytes(q->data, q->len, out, len);
    w32_set_error(0x80092004);                   /* CRYPT_E_NOT_FOUND */
    return FALSE;
}

/* the extended key usages of a certificate as text OIDs: from the extension, and from the property of the store
 * (CERT_ENHKEY_USAGE_PROP_ID, an encoded list), or one of them only */
static BOOL WINAPI CertGetEnhancedKeyUsage(const void *p, DWORD flags, void *out, DWORD *len)
{
    cctx *c = as_ctx(p);
    if (!c || !len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    der_t src[2]; int ns = 0;
    if (!(flags & 4)) for (DWORD i = 0; i < c->info.cExtension; i++)       /* 4: CERT_FIND_PROP_ONLY_ENHKEY_USAGE_FLAG */
        if (!strcmp(c->exts[i].pszObjId ? c->exts[i].pszObjId : "", "2.5.29.37")) { src[ns].p = c->exts[i].Value.pbData; src[ns++].n = c->exts[i].Value.cbData; }
    cprop *q = flags & 2 ? NULL : prop_find(c, 9);                         /* 2: CERT_FIND_EXT_ONLY_ENHKEY_USAGE_FLAG */
    if (q && ns < 2) { src[ns].p = q->data; src[ns++].n = q->len; }
    if (!ns && (flags & 6)) { w32_set_error(0x80092004); return FALSE; }
    char t[1024], one[128];
    DWORD off[32], n = 0, tl = 0;
    if (ns) {                                                              /* both: what is in both */
        der_t l = src[0], seq, oid;
        if (!der_expect(&l, 0x30, &seq)) while (n < 32 && !der_expect(&seq, 0x06, &oid)) {
            int both = ns < 2;
            der_t l2 = src[1 % ns], s2, o2;
            if (!both && !der_expect(&l2, 0x30, &s2)) while (!der_expect(&s2, 0x06, &o2)) both |= o2.n == oid.n && !memcmp(o2.p, oid.p, oid.n);
            int k = both ? oid_text(oid.p, oid.n, one, sizeof one) : -1;
            if (k < 0 || tl + (DWORD)k + 1 > sizeof t) continue;
            memcpy(t + tl, one, (size_t)k + 1); off[n++] = tl; tl += (DWORD)k + 1;
        }
    }
    enum { P = sizeof(void *) };
    DWORD want = 2 * P + n * P + tl;
    if (!out) { *len = want; w32_set_error(ns ? 0 : 0x80092004); return TRUE; }
    if (*len < want) { *len = want; w32_set_error(ERROR_MORE_DATA); return FALSE; }
    u8 *o = out;
    *(DWORD *)o = n; ((char ***)o)[1] = (char **)(o + 2 * P);
    for (DWORD i = 0; i < n; i++) ((char **)(o + 2 * P))[i] = (char *)o + 2 * P + n * P + off[i];
    memcpy(o + 2 * P + n * P, t, tl);
    *len = want;
    w32_set_error(ns ? 0 : 0x80092004);          /* no usage at all: good for everything */
    return TRUE;
}

static BOOL store_props_changed(cctx *c);
static BOOL WINAPI CertSetCertificateContextProperty(const void *p, DWORD id, DWORD flags, const void *data)
{
    (void)flags;
    cctx *c = as_ctx(p);
    if (!c || !id || id == PROP_KEY_DER) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (id == CERT_KEY_PROV_INFO_PROP_ID) {      /* a structure, not a blob */
        const KEY_PROV_INFO *k = data;
        if (k && !k->pwszContainerName) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
        prop_set(c, id, k ? k->pwszContainerName : NULL, k ? (DWORD)(w_len(k->pwszContainerName) + 1) * 2 : 0);
        return store_props_changed(c);
    }
    if (id == 5 || id == 78 || id == 99) { w32_set_error(ERROR_NOT_SUPPORTED); return FALSE; }        /* key handles */
    const BLOB *b = data;
    prop_set(c, id, data ? b->pbData : NULL, data ? b->cbData : 0);
    return store_props_changed(c);
}

static LONG WINAPI CertVerifyTimeValidity(const FILETIME_T *t, const CERT_INFO *i)
{
    u64 now = t ? ((u64)t->hi << 32 | t->lo) : filetime_now();
    u64 nb = (u64)i->NotBefore.hi << 32 | i->NotBefore.lo, na = (u64)i->NotAfter.hi << 32 | i->NotAfter.lo;
    return now < nb ? -1 : now > na ? 1 : 0;
}

static BOOL WINAPI CertCompareCertificateName(DWORD enc, const BLOB *a, const BLOB *b)
{
    (void)enc;
    return a->cbData == b->cbData && !memcmp(a->pbData, b->pbData, a->cbData);
}
static BOOL WINAPI CertCompareCertificate(DWORD enc, const CERT_INFO *a, const CERT_INFO *b)
{
    (void)enc;
    return CertCompareCertificateName(enc, &a->Issuer, &b->Issuer) && a->SerialNumber.cbData == b->SerialNumber.cbData &&
           !memcmp(a->SerialNumber.pbData, b->SerialNumber.pbData, a->SerialNumber.cbData);
}

/* ---- the trust anchors ----------------------------------------------------------------------- */
static x509_store roots;
static volatile int roots_state;                /* 0 not loaded, 1 loaded */
static ulock_t roots_lock;

static u8 *read_file_w(const wchar *path, u32 *size)
{
    HANDLE h = imp_CreateFileW()(path, 0x80000000u, 1, NULL, 3, 0x80, NULL);   /* GENERIC_READ, share read, OPEN_EXISTING */
    if (h == INVALID_HANDLE_VALUE || !h) return NULL;
    u32 n = imp_GetFileSize()(h, NULL), got = 0;
    u8 *b = n < (64u << 20) ? proc_alloc(n + 1) : NULL;
    if (b && (!imp_ReadFile()(h, b, n, &got, NULL) || got != n)) { proc_free(b); b = NULL; }
    imp_CloseHandle()(h);
    if (b) { b[n] = 0; *size = n; }
    return b;
}

static const wchar *wlit(const char *s, wchar *buf, int max)  /* ASCII literal -> UTF-16 */
{
    int i = 0;
    for (; s[i] && i < max - 1; i++) buf[i] = (u8)s[i];
    buf[i] = 0;
    return buf;
}

/* every certificate of a registry store: HK\path\Certificates\<thumbprint>\Blob */
typedef void (*reg_cert_fn)(void *ctx, const u8 *der, u32 len, const u8 *blob, u32 size);      /* blob: with the other properties */
static int reg_store_walk(HANDLE root, const char *path, reg_cert_fn fn, void *ctx)
{
    wchar wp[160];
    HANDLE k;
    if (imp_RegOpenKeyExW()(root, wlit(path, wp, 160), 0, KEY_READ, &k)) return 0;
    int n = 0;
    for (u32 i = 0;; i++) {
        wchar name[64];
        u32 nl = 64;
        if (imp_RegEnumKeyExW()(k, i, name, &nl, NULL, NULL, NULL, NULL)) break;
        HANDLE sub;
        wchar blobname[8];
        if (imp_RegOpenKeyExW()(k, name, 0, KEY_READ, &sub)) continue;
        u32 type, size = 0;
        if (!imp_RegQueryValueExW()(sub, wlit("Blob", blobname, 8), NULL, &type, NULL, &size) && size) {
            u8 *b = proc_alloc(size);
            if (b && !imp_RegQueryValueExW()(sub, blobname, NULL, &type, b, &size)) {
                /* serialized properties: { u32 id, u32 reserved, u32 length, data }...; the certificate is id 32 */
                for (u32 off = 0; off + 12 <= size; ) {
                    u32 id = ld32le(b + off), len = ld32le(b + off + 8);
                    if (len > size - off - 12) break;
                    if (id == 32) { fn(ctx, b + off + 12, len, b, size); n++; break; }
                    off += 12 + len;
                }
            }
            proc_free(b);
        }
        imp_RegCloseKey()(sub);
    }
    imp_RegCloseKey()(k);
    return n;
}

static void add_to_roots(void *ctx, const u8 *der, u32 len, const u8 *blob, u32 size) { (void)blob; (void)size; x509_store_add(ctx, der, len); }

static const char *const root_paths[][2] = {
    { "LM", "SOFTWARE\\Microsoft\\SystemCertificates\\ROOT\\Certificates" },
    { "LM", "SOFTWARE\\Microsoft\\SystemCertificates\\AuthRoot\\Certificates" },
    { "CU", "Software\\Microsoft\\SystemCertificates\\Root\\Certificates" },
};

const x509_store *crypt32_roots(void)
{
    if (roots_state == 1) return &roots;
    ulock(&roots_lock);
    if (roots_state != 1) {
        x509_store_free(&roots);
        x509_store_init(&roots);
        wchar path[64];
        u32 size;
        u8 *pem = read_file_w(wlit("C:\\PORTALS\\SYSTEM\\certs.pem", path, 64), &size);
        int from_file = pem ? x509_store_add_pem(&roots, (const char *)pem, size) : 0;
        proc_free(pem);
        int from_reg = 0;
        for (int i = 0; i < 3; i++)
            from_reg += reg_store_walk(root_paths[i][0][0] == 'L' ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, root_paths[i][1], add_to_roots, &roots);
        crypt_log("[crypt32] trust anchors: %d from C:\\PORTALS\\SYSTEM\\certs.pem, %d from the registry", from_file, from_reg);
        __asm__ volatile("" ::: "memory");
        roots_state = 1;
    }
    uunlock(&roots_lock);
    return &roots;
}
void crypt32_roots_changed(void) { roots_state = 0; }

/* ---- stores ---------------------------------------------------------------------------------- */
#define STORE_MAGIC 0x53544F52u
struct store {
    u32 magic;
    volatile int refs;
    int system;                                  /* a registry-backed system store */
    int is_root;
    HANDLE hive;
    char regpath[128];                           /* ...\SystemCertificates\<NAME>\Certificates */
    cctx **certs; int n, cap;
    struct store *kids[16]; int nkids;           /* a collection (CERT_STORE_PROV_COLLECTION): the stores it shows as one */
    ulock_t lock;
};
/* the i-th certificate of a store, or of the stores of a collection one after the other */
static cctx *store_nth(const store *s, int i)
{
    if (i < s->n) return s->certs[i];
    i -= s->n;
    for (int k = 0; k < s->nkids; k++) { if (i < s->kids[k]->n) return s->kids[k]->certs[i]; i -= s->kids[k]->n; }
    return NULL;
}

static store *as_store(void *h) { store *s = h; return s && s->magic == STORE_MAGIC ? s : NULL; }

static void store_append(store *s, cctx *c)      /* takes a reference */
{
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 32;
        cctx **nn = proc_realloc(s->certs, sizeof *nn * (size_t)nc);
        if (!nn) return;
        s->certs = nn; s->cap = nc;
    }
    s->certs[s->n++] = c;
}

/* Windows' form of CERT_KEY_PROV_INFO in the registry: seven numbers (the texts as offsets), then the texts */
static void load_key_info(cctx *c, const u8 *p, u32 n)
{
    u32 at = n >= 28 ? ld32le(p) : 0, k = 0;
    wchar name[KEY_NAME_MAX];
    if (at < 28 || at >= n) return;
    for (; k < KEY_NAME_MAX - 1 && at + 2 * k + 1 < n; k++) if (!(name[k] = (wchar)(p[at + 2 * k] | p[at + 2 * k + 1] << 8))) break;
    name[k] = 0;
    prop_set(c, CERT_KEY_PROV_INFO_PROP_ID, name, (k + 1) * 2);
}
static void load_into_store(void *ctx, const u8 *der, u32 len, const u8 *blob, u32 size)
{
    store *s = ctx;
    for (int i = 0; i < s->n; i++) if (s->certs[i]->x->len == len && !memcmp(s->certs[i]->x->der, der, len)) return;
    x509 *x = x509_new(der, len);
    if (x) { cctx *c = ctx_from_x509(x); if (!c) return;
        for (u32 off = 0; blob && off + 12 <= size; ) {
            u32 id = ld32le(blob + off), n = ld32le(blob + off + 8);
            if (n > size - off - 12) break;
            if (id == CERT_KEY_PROV_INFO_PROP_ID) load_key_info(c, blob + off + 12, n);
            else if (id != 32 && id != CERT_SHA1_HASH_PROP_ID && id != PROP_KEY_DER) prop_set(c, id, blob + off + 12, n);
            off += 12 + n;
        }
        c->pub.hCertStore = s;
        store_append(s, c);
    }
}

#define CERT_STORE_PROV_MEMORY ((const char *)(u64)2)
#define CERT_STORE_PROV_SYSTEM_A ((const char *)(u64)9)
#define CERT_STORE_PROV_SYSTEM_W ((const char *)(u64)10)
#define CERT_STORE_PROV_SYSTEM_REGISTRY_W ((const char *)(u64)13)
#define CERT_STORE_PROV_COLLECTION ((const char *)(u64)11)
#define CERT_SYSTEM_STORE_CURRENT_USER  0x00010000
#define CERT_SYSTEM_STORE_LOCAL_MACHINE 0x00020000
#define CERT_SYSTEM_STORE_LOCATION_MASK 0x00FF0000

static void *open_system(const char *name, DWORD flags)
{
    store *s = proc_alloc(sizeof *s);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->magic = STORE_MAGIC; s->refs = 1; s->system = 1;
    int lm = (flags & CERT_SYSTEM_STORE_LOCATION_MASK) == CERT_SYSTEM_STORE_LOCAL_MACHINE;
    s->hive = lm ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    char up[32];
    int i = 0;
    for (; name[i] && i < 31; i++) up[i] = (name[i] >= 'a' && name[i] <= 'z') ? (char)(name[i] - 32) : name[i];
    up[i] = 0;
    s->is_root = !strcmp(up, "ROOT");
    fmt_snprintf(s->regpath, sizeof s->regpath, "%s\\Microsoft\\SystemCertificates\\%s\\Certificates", lm ? "SOFTWARE" : "Software", up);
    if (s->is_root) {                             /* everything Portals trusts: file + all registry roots */
        const x509_store *r = crypt32_roots();
        for (int k = 0; k < r->n; k++) load_into_store(s, r->certs[k]->der, (u32)r->certs[k]->len, NULL, 0);
    } else reg_store_walk(s->hive, s->regpath, load_into_store, s);
    return s;
}

static void *WINAPI CertOpenStore(const char *prov, DWORD enc, uptr hprov, DWORD flags, const void *para)
{
    (void)enc; (void)hprov;
    if ((uptr)prov > 0xFFFF)                       /* the providers have names, too */
        prov = !strcmp(prov, "Memory") ? CERT_STORE_PROV_MEMORY : !strcmp(prov, "Collection") ? CERT_STORE_PROV_COLLECTION :
               !strcmp(prov, "System") || !strcmp(prov, "SystemW") ? CERT_STORE_PROV_SYSTEM_W : !strcmp(prov, "SystemA") ? CERT_STORE_PROV_SYSTEM_A : (const char *)0;
    if (prov == CERT_STORE_PROV_MEMORY || prov == CERT_STORE_PROV_COLLECTION) {
        store *s = proc_alloc(sizeof *s);
        if (!s) return NULL;
        memset(s, 0, sizeof *s);
        s->magic = STORE_MAGIC; s->refs = 1;
        return s;
    }
    char name[64] = "";
    if (prov == CERT_STORE_PROV_SYSTEM_W || prov == CERT_STORE_PROV_SYSTEM_REGISTRY_W) {
        const wchar *w = para;
        int i = 0;
        for (; w && w[i] && i < 63; i++) name[i] = (char)w[i];
        name[i] = 0;
    } else if (prov == CERT_STORE_PROV_SYSTEM_A) {
        const char *a = para;
        int i = 0;
        for (; a && a[i] && i < 63; i++) name[i] = a[i];
        name[i] = 0;
    } else { w32_set_error(ERROR_FILE_NOT_FOUND); return NULL; }
    if (!name[0]) { w32_set_error(ERROR_INVALID_PARAMETER); return NULL; }
    DWORD loc = flags & CERT_SYSTEM_STORE_LOCATION_MASK;    /* services, group policy, enterprise: there are none */
    if (loc && loc != CERT_SYSTEM_STORE_CURRENT_USER && loc != CERT_SYSTEM_STORE_LOCAL_MACHINE) { w32_set_error(ERROR_FILE_NOT_FOUND); return NULL; }
    return open_system(name, flags);
}

static void *WINAPI CertOpenSystemStoreW(uptr prov, const wchar *name)
{
    (void)prov;
    char n[64];
    int i = 0;
    for (; name && name[i] && i < 63; i++) n[i] = (char)name[i];
    n[i] = 0;
    return open_system(n, CERT_SYSTEM_STORE_CURRENT_USER);
}
static void *WINAPI CertOpenSystemStoreA(uptr prov, const char *name) { (void)prov; return open_system(name ? name : "", CERT_SYSTEM_STORE_CURRENT_USER); }

static BOOL WINAPI CertCloseStore(void *h, DWORD flags)
{
    (void)flags;
    store *s = as_store(h);
    if (!s) return TRUE;
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_SEQ_CST) > 0) return TRUE;
    for (int i = 0; i < s->n; i++) { s->certs[i]->pub.hCertStore = NULL; CertFreeCertificateContext(s->certs[i]); }      /* (a program may still have them) */
    for (int i = 0; i < s->nkids; i++) CertCloseStore(s->kids[i], 0);
    proc_free(s->certs);
    s->magic = 0;
    proc_free(s);
    return TRUE;
}
static void *WINAPI CertDuplicateStore(void *h) { store *s = as_store(h); if (s) __atomic_add_fetch(&s->refs, 1, __ATOMIC_SEQ_CST); return h; }

static BOOL WINAPI CertAddStoreToCollection(void *coll, void *sib, DWORD flags, DWORD prio)
{
    (void)flags; (void)prio;
    store *c = as_store(coll), *s = as_store(sib);
    if (!c) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!s) return TRUE;                         /* allowed: nothing to add */
    if (s == c || s->nkids || c->nkids == 16) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    c->kids[c->nkids++] = CertDuplicateStore(s);
    return TRUE;
}
static void WINAPI CertRemoveStoreFromCollection(void *coll, void *sib)
{
    store *c = as_store(coll);
    for (int i = 0; c && i < c->nkids; i++) if (c->kids[i] == sib) {
        c->kids[i] = c->kids[--c->nkids];
        CertCloseStore(sib, 0);
        return;
    }
}

static const void *WINAPI CertEnumCertificatesInStore(void *h, const void *prev)
{
    store *s = as_store(h);
    if (!s) { w32_set_error(ERROR_INVALID_HANDLE); return NULL; }
    int i = 0;
    cctx *c;
    if (prev) {
        for (; (c = store_nth(s, i)) != NULL; i++) if (c == prev) { i++; break; }
        CertFreeCertificateContext(prev);
    }
    c = store_nth(s, i);
    if (!c) { w32_set_error(0x80092004); return NULL; }
    if (i < s->n) c->pub.hCertStore = s;
    return CertDuplicateCertificateContext(c);
}

/* no store holds revocation lists (what CertGetCertificateChain fetches is its own business) */
static const void *WINAPI CertEnumCRLsInStore(void *h, const void *prev) { (void)h; (void)prev; w32_set_error(0x80092004); return NULL; }
static BOOL WINAPI CertFreeCRLContext(const void *c) { (void)c; return TRUE; }

/* persist a certificate in the registry store: <thumbprint>\Blob = { 3: SHA-1 } { its properties } { 32: certificate } */
static int reg_store_write(store *s, const cctx *c)
{
    const x509 *x = c->x;
    char path[200], hex[41];
    for (int i = 0; i < 20; i++) fmt_snprintf(hex + 2 * i, 3, "%02X", x->sha1[i]);
    fmt_snprintf(path, sizeof path, "%s\\%s", s->regpath, hex);
    wchar wp[200];
    HANDLE k;
    if (imp_RegCreateKeyExW()(s->hive, wlit(path, wp, 200), 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)) return -1;
    u32 total = 12 + 20 + 12 + (u32)x->len, pn = sizeof ksp_name * 2;
    for (const cprop *q = c->props; q; q = q->next) if (q->id != PROP_KEY_DER) total += 12 + q->len + (q->id == CERT_KEY_PROV_INFO_PROP_ID ? 28 + pn : 0);
    u8 *b = proc_alloc(total), *p = b;
    if (!b) { imp_RegCloseKey()(k); return -1; }
#define ENTRY(i, l) (st32le(p, i), st32le(p + 4, 1), st32le(p + 8, l), p += 12)
    ENTRY(3, 20); memcpy(p, x->sha1, 20); p += 20;
    for (const cprop *q = c->props; q; q = q->next) {
        if (q->id == PROP_KEY_DER) continue;
        if (q->id == CERT_KEY_PROV_INFO_PROP_ID) {
            ENTRY(q->id, 28 + q->len + pn);
            memset(p, 0, 28);
            st32le(p, 28); st32le(p + 4, 28 + q->len);
            memcpy(p + 28, q->data, q->len);
            for (u32 i = 0; i < sizeof ksp_name; i++) { p[28 + q->len + 2 * i] = (u8)ksp_name[i]; p[29 + q->len + 2 * i] = 0; }
            p += 28 + q->len + pn;
        } else { ENTRY(q->id, q->len); memcpy(p, q->data, q->len); p += q->len; }
    }
    ENTRY(32, (u32)x->len); memcpy(p, x->der, x->len);
    wchar bn[8];
    LONG r = imp_RegSetValueExW()(k, wlit("Blob", bn, 8), 0, REG_BINARY, b, total);
    proc_free(b);
    imp_RegCloseKey()(k);
    return r ? -1 : 0;
}
/* a property of a certificate in a system store was set: written there, too */
static BOOL store_props_changed(cctx *c)
{
    store *s = as_store(c->pub.hCertStore);
    if (!s || !s->system) return TRUE;
    for (int i = 0; i < s->n; i++) if (s->certs[i] == c) { if (!reg_store_write(s, c)) return TRUE; w32_set_error(ERROR_ACCESS_DENIED); return FALSE; }
    return TRUE;
}
static void reg_store_delete(store *s, const x509 *x)
{
    char path[200], hex[41];
    for (int i = 0; i < 20; i++) fmt_snprintf(hex + 2 * i, 3, "%02X", x->sha1[i]);
    fmt_snprintf(path, sizeof path, "%s\\%s", s->regpath, hex);
    wchar wp[200];
    imp_RegDeleteTreeW()(s->hive, wlit(path, wp, 200));
}

#define CERT_STORE_ADD_NEW 1
#define CERT_STORE_ADD_USE_EXISTING 2
#define CERT_STORE_ADD_REPLACE_EXISTING 3
#define CERT_STORE_ADD_ALWAYS 4
static void copy_props(cctx *to, const cctx *from)
{
    for (const cprop *q = from->props; q; q = q->next) prop_set(to, q->id, q->data, q->len);
}
/* a certificate that comes with its private key into a store that lasts: the key is kept, too */
static int keep_key(cctx *c)
{
    cprop *q = prop_find(c, PROP_KEY_DER);
    wchar name[KEY_NAME_MAX];
    if (!q) return 0;
    if (key_store(q->data, q->len, c->x, name)) return -1;
    prop_set(c, PROP_KEY_DER, NULL, 0);
    return prop_set(c, CERT_KEY_PROV_INFO_PROP_ID, name, (DWORD)(w_len(name) + 1) * 2);
}
static BOOL add_x509(store *s, x509 *x, DWORD disp, const void **out, const cctx *from)
{
    if (s->nkids) s = s->kids[0];                /* a collection: into its first store */
    for (int i = 0; i < s->n; i++)
        if (s->certs[i]->x->len == x->len && !memcmp(s->certs[i]->x->der, x->der, x->len)) {
            x509_delete(x);
            if (disp == CERT_STORE_ADD_NEW) { w32_set_error(0x80092005); return FALSE; }   /* CRYPT_E_EXISTS */
            if (from && from != s->certs[i] && from->props) {
                copy_props(s->certs[i], from);
                if (s->system && (keep_key(s->certs[i]) || reg_store_write(s, s->certs[i]))) { w32_set_error(ERROR_ACCESS_DENIED); return FALSE; }
            }
            if (out) *out = CertDuplicateCertificateContext(s->certs[i]);
            return TRUE;
        }
    cctx *c = ctx_from_x509(x);
    if (!c) return FALSE;
    c->pub.hCertStore = s;
    if (from) copy_props(c, from);
    if (s->system && (keep_key(c) || reg_store_write(s, c))) { CertFreeCertificateContext(c); w32_set_error(ERROR_ACCESS_DENIED); return FALSE; }
    store_append(s, c);
    if (s->system && s->is_root) {
        crypt32_roots_changed();
        char name[160];
        x509_name_string(&c->x->subject, name, sizeof name);
        crypt_log("[crypt32] added to the Root store: %s", name);
    }
    if (out) *out = CertDuplicateCertificateContext(c);
    return TRUE;
}

static BOOL WINAPI CertAddEncodedCertificateToStore(void *h, DWORD enc, const u8 *der, DWORD len, DWORD disp, const void **out)
{
    (void)enc;
    store *s = as_store(h);
    if (out) *out = NULL;
    if (!s || !der) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    x509 *x = x509_new(der, len);
    if (!x) { w32_set_error(0x8009310B); return FALSE; }
    return add_x509(s, x, disp, out, NULL);
}

static BOOL WINAPI CertAddCertificateContextToStore(void *h, const void *ctx, DWORD disp, const void **out)
{
    cctx *c = as_ctx(ctx);
    if (out) *out = NULL;
    if (!c) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!h) { if (out) *out = CertDuplicateCertificateContext(c); return TRUE; }
    store *s = as_store(h);
    x509 *x = s ? x509_new(c->x->der, c->x->len) : NULL;
    if (!x) { w32_set_error(s ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER); return FALSE; }
    return add_x509(s, x, disp, out, c);
}

static BOOL WINAPI CertDeleteCertificateFromStore(const void *ctx)
{
    cctx *c = as_ctx(ctx);
    if (!c) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    store *s = as_store(c->pub.hCertStore);
    if (s) {
        for (int i = 0; i < s->n; i++)
            if (s->certs[i]->x->len == c->x->len && !memcmp(s->certs[i]->x->der, c->x->der, c->x->len)) {
                cctx *old = s->certs[i];
                memmove(s->certs + i, s->certs + i + 1, sizeof *s->certs * (size_t)(s->n - i - 1));
                s->n--;
                if (s->system) reg_store_delete(s, old->x);
                if (s->is_root) crypt32_roots_changed();
                CertFreeCertificateContext(old);
                break;
            }
    }
    CertFreeCertificateContext(ctx);             /* the function always frees its argument */
    return TRUE;
}

/* ---- names ------------------------------------------------------------------------------------ */
#define CERT_SIMPLE_NAME_STR 1
#define CERT_OID_NAME_STR 2
#define CERT_X500_NAME_STR 3
#define CERT_NAME_EMAIL_TYPE 1
#define CERT_NAME_RDN_TYPE 2
#define CERT_NAME_ATTR_TYPE 3
#define CERT_NAME_SIMPLE_DISPLAY_TYPE 4
#define CERT_NAME_FRIENDLY_DISPLAY_TYPE 5
#define CERT_NAME_DNS_TYPE 6
#define CERT_NAME_URL_TYPE 7
#define CERT_NAME_UPN_TYPE 8
#define CERT_NAME_ISSUER_FLAG 1

/* text -> caller's buffer (A or W), Windows conventions: returns characters incl. NUL */
static DWORD give_text(const char *s, void *out, DWORD cch, int wide)
{
    size_t n = strlen(s);
    if (wide) {
        wchar *w = utf8_to_w(s, n);
        size_t wl = w_len(w);
        if (out && cch) {
            size_t k = wl < cch - 1 ? wl : cch - 1;
            memcpy(out, w, k * 2);
            ((wchar *)out)[k] = 0;
        }
        proc_free(w);
        return (DWORD)wl + 1;
    }
    if (out && cch) {
        size_t k = n < cch - 1 ? n : cch - 1;
        memcpy(out, s, k);
        ((char *)out)[k] = 0;
    }
    return (DWORD)n + 1;
}

static void simple_display(const x509 *x, int issuer, char *out, size_t max)
{
    const der_t *nm = issuer ? &x->issuer : &x->subject;
    static const u8 oids[][3] = { { 0x55, 0x04, 0x03 }, { 0x55, 0x04, 0x0b }, { 0x55, 0x04, 0x0a } };   /* CN, OU, O */
    for (int i = 0; i < 3; i++) if (x509_name_attr(nm, oids[i], 3, out, max) && out[0]) return;
    if (x509_name_attr(nm, (const u8 *)"\x2a\x86\x48\x86\xf7\x0d\x01\x09\x01", 9, out, max) && out[0]) return;
    out[0] = 0;
}

static DWORD name_string(const void *ctx, DWORD type, DWORD flags, const void *para, void *out, DWORD cch, int wide)
{
    cctx *c = as_ctx(ctx);
    char buf[512] = "";
    if (c) {
        const x509 *x = c->x;
        int issuer = flags & CERT_NAME_ISSUER_FLAG;
        cprop *fn = type == CERT_NAME_FRIENDLY_DISPLAY_TYPE && !issuer ? prop_find(c, CERT_FRIENDLY_NAME_PROP_ID) : NULL;
        if (fn && fn->len > 2 && fn->len < 300) { size_t k = utf16_to_utf8((const wchar *)fn->data, fn->len / 2 - 1, buf, sizeof buf - 1); buf[k] = 0; }
        else if (type == CERT_NAME_SIMPLE_DISPLAY_TYPE || type == CERT_NAME_FRIENDLY_DISPLAY_TYPE) simple_display(x, issuer, buf, sizeof buf);
        else if (type == CERT_NAME_RDN_TYPE) x509_name_string(issuer ? &x->issuer : &x->subject, buf, sizeof buf);
        else if (type == CERT_NAME_ATTR_TYPE) {
            const char *oid = para ? para : "2.5.4.3";
            static const struct { const char *t; const u8 *o; } map[] = { { "2.5.4.3", (const u8 *)"\x55\x04\x03" }, { "2.5.4.10", (const u8 *)"\x55\x04\x0a" },
                                                                         { "2.5.4.11", (const u8 *)"\x55\x04\x0b" }, { "2.5.4.6", (const u8 *)"\x55\x04\x06" } };
            for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) if (!strcmp(oid, map[i].t)) x509_name_attr(issuer ? &x->issuer : &x->subject, map[i].o, 3, buf, sizeof buf);
        } else if (type == CERT_NAME_DNS_TYPE) {
            if (!issuer && x->has_dns_san) {           /* the first dNSName */
                der_t g = x->san, v;
                u8 t;
                while (!der_read(&g, &t, &v, NULL)) if (t == 0x82 && v.n < sizeof buf) { memcpy(buf, v.p, v.n); buf[v.n] = 0; break; }
            } else x509_name_attr(issuer ? &x->issuer : &x->subject, (const u8 *)"\x55\x04\x03", 3, buf, sizeof buf);
        } else if (type == CERT_NAME_EMAIL_TYPE)
            x509_name_attr(issuer ? &x->issuer : &x->subject, (const u8 *)"\x2a\x86\x48\x86\xf7\x0d\x01\x09\x01", 9, buf, sizeof buf);
    }
    return give_text(buf, out, cch, wide);
}
static DWORD WINAPI CertGetNameStringW(const void *c, DWORD t, DWORD f, const void *p, wchar *o, DWORD n) { return name_string(c, t, f, p, o, n, 1); }
static DWORD WINAPI CertGetNameStringA(const void *c, DWORD t, DWORD f, const void *p, char *o, DWORD n) { return name_string(c, t, f, p, o, n, 0); }

static DWORD name_to_str(const BLOB *b, DWORD type, void *out, DWORD cch, int wide)
{
    char buf[1024] = "";
    if (b && b->pbData) {
        der_t nm = { b->pbData, b->cbData };
        x509_name_string(&nm, buf, sizeof buf);
        if ((type & 0xFF) == CERT_SIMPLE_NAME_STR) {     /* values only */
            char t[1024];
            size_t o = 0;
            for (const char *p = buf; *p; ) {
                const char *eq = strchr(p, '=');
                if (!eq) break;
                const char *e = strstr(eq, ", ");
                size_t vl = e ? (size_t)(e - eq - 1) : strlen(eq + 1);
                if (o && o + 2 < sizeof t) { t[o++] = ','; t[o++] = ' '; }
                if (o + vl < sizeof t) { memcpy(t + o, eq + 1, vl); o += vl; }
                p = e ? e + 2 : eq + 1 + vl;
            }
            t[o] = 0;
            memcpy(buf, t, o + 1);
        }
    }
    return give_text(buf, out, cch, wide);
}
static DWORD WINAPI CertNameToStrW(DWORD enc, const BLOB *b, DWORD t, wchar *o, DWORD n) { (void)enc; return name_to_str(b, t, o, n, 1); }
static DWORD WINAPI CertNameToStrA(DWORD enc, const BLOB *b, DWORD t, char *o, DWORD n) { (void)enc; return name_to_str(b, t, o, n, 0); }

#define CERT_FIND_ANY 0
#define CERT_FIND_SHA1_HASH 0x10000
#define CERT_FIND_SUBJECT_NAME 0x20007
#define CERT_FIND_ISSUER_NAME 0x20004
#define CERT_FIND_SUBJECT_STR_A 0x70007
#define CERT_FIND_SUBJECT_STR_W 0x80007
#define CERT_FIND_ISSUER_STR_A 0x70004
#define CERT_FIND_ISSUER_STR_W 0x80004
#define CERT_FIND_EXISTING 0xD0000
#define CERT_FIND_HAS_PRIVATE_KEY 0x150000
static int contains_ci(const char *h, const char *n)
{
    size_t nl = strlen(n);
    for (; *h; h++) {
        size_t i = 0;
        while (i < nl && h[i] && tolower_((u8)h[i]) == tolower_((u8)n[i])) i++;
        if (i == nl) return 1;
    }
    return !nl;
}
static const void *WINAPI CertFindCertificateInStore(void *h, DWORD enc, DWORD flags, DWORD type, const void *para, const void *prev)
{
    (void)enc; (void)flags;
    store *s = as_store(h);
    if (!s) { w32_set_error(ERROR_INVALID_HANDLE); return NULL; }
    int start = 0;
    if (prev) {
        for (cctx *c; (c = store_nth(s, start)) != NULL; start++) if (c == prev) { start++; break; }
        CertFreeCertificateContext(prev);
    }
    char want[256] = "";
    if (type == CERT_FIND_SUBJECT_STR_W || type == CERT_FIND_ISSUER_STR_W) {
        char *u = w_to_utf8(para, (size_t)-1);
        if (u) { size_t l = strlen(u); if (l > 255) l = 255; memcpy(want, u, l); want[l] = 0; proc_free(u); }
    } else if ((type == CERT_FIND_SUBJECT_STR_A || type == CERT_FIND_ISSUER_STR_A) && para) {
        size_t l = strlen(para); if (l > 255) l = 255; memcpy(want, para, l); want[l] = 0;
    }
    cctx *cur;
    for (int i = start; (cur = store_nth(s, i)) != NULL; i++) {
        const x509 *x = cur->x;
        int ok = 0;
        char nm[512];
        switch (type) {
        case CERT_FIND_ANY: ok = 1; break;
        case CERT_FIND_SHA1_HASH: { const BLOB *b = para; ok = b && b->cbData == 20 && !memcmp(b->pbData, x->sha1, 20); break; }
        case CERT_FIND_SUBJECT_NAME: case CERT_FIND_ISSUER_NAME: {
            const BLOB *b = para;
            const der_t *n = type == CERT_FIND_SUBJECT_NAME ? &x->subject : &x->issuer;
            ok = b && b->cbData == n->n && !memcmp(b->pbData, n->p, n->n);
            break;
        }
        case CERT_FIND_SUBJECT_STR_A: case CERT_FIND_SUBJECT_STR_W: case CERT_FIND_ISSUER_STR_A: case CERT_FIND_ISSUER_STR_W:
            x509_name_string(type == CERT_FIND_SUBJECT_STR_A || type == CERT_FIND_SUBJECT_STR_W ? &x->subject : &x->issuer, nm, sizeof nm);
            ok = contains_ci(nm, want);
            break;
        case CERT_FIND_HAS_PRIVATE_KEY: ok = prop_find(cur, CERT_KEY_PROV_INFO_PROP_ID) || prop_find(cur, PROP_KEY_DER); break;
        case CERT_FIND_EXISTING: { cctx *o = as_ctx(para); ok = o && o->x->len == x->len && !memcmp(o->x->der, x->der, x->len); break; }
        }
        if (ok) { if (i < s->n) cur->pub.hCertStore = s; return CertDuplicateCertificateContext(cur); }
    }
    w32_set_error(0x80092004);
    return NULL;
}

/* ---- chains ------------------------------------------------------------------------------------- */
typedef struct { DWORD dwErrorStatus, dwInfoStatus; } TRUST_STATUS;
typedef struct { DWORD cbSize; const void *pCertContext; TRUST_STATUS TrustStatus; void *pRevocationInfo, *pIssuanceUsage, *pApplicationUsage; const wchar *pwszExtendedErrorInfo; } CHAIN_ELEMENT;
typedef struct { DWORD cbSize; TRUST_STATUS TrustStatus; DWORD cElement; CHAIN_ELEMENT **rgpElement; void *pTrustListInfo; BOOL fHasRevocationFreshnessTime; DWORD dwRevocationFreshnessTime; } SIMPLE_CHAIN;
typedef struct { DWORD cbSize; TRUST_STATUS TrustStatus; DWORD cChain; SIMPLE_CHAIN **rgpChain; DWORD cLowerQualityChainContext; void **rgpLowerQualityChainContext;
                 BOOL fHasRevocationFreshnessTime; DWORD dwRevocationFreshnessTime; DWORD dwCreateFlags; u8 ChainId[16]; } CHAIN_CONTEXT;
typedef struct {
    CHAIN_CONTEXT ctx;                           /* first */
    SIMPLE_CHAIN simple;
    SIMPLE_CHAIN *simple_p;
    CHAIN_ELEMENT elem[X509_MAX_CHAIN];
    CHAIN_ELEMENT *elem_p[X509_MAX_CHAIN];
    u32 magic;
    volatile int refs;
    int x509_error;                              /* X509_E_* without the host name check */
    const void *leaf;
} chain_t;
#define CHAIN_MAGIC 0x4348414Eu
#define CERT_TRUST_HAS_EXACT_MATCH_ISSUER 0x1
#define CERT_TRUST_HAS_KEY_MATCH_ISSUER 0x2
#define CERT_TRUST_IS_SELF_SIGNED 0x8
#define CERT_TRUST_HAS_PREFERRED_ISSUER 0x100
#define CERT_TRUST_IS_COMPLEX_CHAIN 0x10000

/* a chain engine of the program's own: with hExclusiveRoot only that store is trusted, not the machine's roots */
#define ENGINE_MAGIC 0x454E4731u
typedef struct { u32 magic; x509_store roots; } engine_t;
static BOOL WINAPI CertCreateCertificateChainEngine(const u8 *cfg, void **out)
{
    if (!cfg || !out) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD cb = *(const DWORD *)cfg;                   /* CERT_CHAIN_ENGINE_CONFIG: hExclusiveRoot at 64 (Windows 7+) */
    store *ex = cb >= 72 ? as_store(*(void *const *)(cfg + 64)) : NULL;
    engine_t *e = proc_alloc(sizeof *e);
    if (!e) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    e->magic = ENGINE_MAGIC;
    x509_store_init(&e->roots);
    const x509_store *sys = ex ? NULL : crypt32_roots();
    cctx *c;
    for (int i = 0; ex && (c = store_nth(ex, i)) != NULL; i++) x509_store_add(&e->roots, c->x->der, c->x->len);
    for (int i = 0; sys && i < sys->n; i++) x509_store_add(&e->roots, sys->certs[i]->der, sys->certs[i]->len);
    *out = e;
    return TRUE;
}
static void WINAPI CertFreeCertificateChainEngine(engine_t *e)
{
    if ((uptr)e < 0x10000 || e->magic != ENGINE_MAGIC) return;
    e->magic = 0;
    x509_store_free(&e->roots);
    proc_free(e);
}

static BOOL WINAPI CertGetCertificateChain(void *engine, const void *pcert, const FILETIME_T *ptime, void *extra_store,
                                           const void *para, DWORD flags, void *reserved, const void **out)
{
    (void)reserved;
    engine_t *eng = (uptr)engine >= 0x10000 && ((engine_t *)engine)->magic == ENGINE_MAGIC ? engine : NULL;
    int purpose = X509_PURPOSE_SERVER;            /* CERT_CHAIN_PARA.RequestedUsage: { type, count, OIDs } */
    if (para && *(const DWORD *)para >= 32 && *(const DWORD *)((const u8 *)para + 16)) {
        char *const *o = *(char *const *const *)((const u8 *)para + 24);
        if (o && (uptr)o[0] > 0xFFFF && !strcmp(o[0], "1.3.6.1.5.5.7.3.2")) purpose = X509_PURPOSE_CLIENT;
    }
    cctx *c = as_ctx(pcert);
    if (out) *out = NULL;
    if (!c || !out) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    /* candidates: the leaf, what came with it (Schannel), the additional store, then the trust anchors */
    x509 *peer[64];
    int np = 0;
    peer[np++] = c->x;
    for (int i = 0; i < c->nextra && np < 64; i++) peer[np++] = c->extra[i];
    store *xs = as_store(extra_store);
    cctx *xc;
    if (xs) for (int i = 0; np < 64 && (xc = store_nth(xs, i)) != NULL; i++) peer[np++] = xc->x;
    s64 now = ptime ? ft_to_unix((u64)ptime->hi << 32 | ptime->lo) : tls_time();
    x509_chain ch;
    x509_verify_chain(eng ? &eng->roots : crypt32_roots(), peer, np, NULL, now, purpose, &ch);
    chain_t *k = proc_alloc(sizeof *k);
    if (!k) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memset(k, 0, sizeof *k);
    k->magic = CHAIN_MAGIC; k->refs = 1; k->x509_error = ch.error;
    k->ctx.cbSize = sizeof k->ctx;
    k->ctx.cChain = 1;
    k->simple_p = &k->simple;
    k->ctx.rgpChain = &k->simple_p;
    k->simple.cbSize = sizeof k->simple;
    k->simple.cElement = (DWORD)ch.n;
    k->simple.rgpElement = k->elem_p;
    for (int i = 0; i < ch.n; i++) {
        CHAIN_ELEMENT *e = &k->elem[i];
        k->elem_p[i] = e;
        e->cbSize = sizeof *e;
        e->pCertContext = i == 0 ? CertDuplicateCertificateContext(c) : crypt32_ctx_new(ch.certs[i]->der, ch.certs[i]->len);
        e->TrustStatus.dwErrorStatus = ch.elem_status[i];
        e->TrustStatus.dwInfoStatus = i + 1 < ch.n ? CERT_TRUST_HAS_KEY_MATCH_ISSUER : 0;
        if (x509_self_issued(ch.certs[i])) e->TrustStatus.dwInfoStatus |= CERT_TRUST_IS_SELF_SIGNED;
    }
    u32 st = ch.status;
    if (!ch.trusted && ch.n && x509_self_issued(ch.certs[ch.n - 1]) && !(st & X509_TRUST_PARTIAL_CHAIN)) {
        st |= X509_TRUST_UNTRUSTED_ROOT;
        k->elem[ch.n - 1].TrustStatus.dwErrorStatus |= X509_TRUST_UNTRUSTED_ROOT;
    }
    if (st & X509_TRUST_PARTIAL_CHAIN && ch.n) k->elem[ch.n - 1].TrustStatus.dwErrorStatus |= X509_TRUST_PARTIAL_CHAIN;
    /* revocation: only if asked for, and then an answer that does not come is reported (the program decides) */
    int upto = flags & 0x20000000 ? ch.n : flags & 0x40000000 ? ch.n - 1 : flags & 0x10000000 ? 1 : 0;       /* CHAIN, CHAIN_EXCLUDE_ROOT, END_CERT */
    for (int i = 0; i < upto && i < ch.n; i++) {
        if (x509_self_issued(ch.certs[i])) continue;                             /* a root says nothing about itself */
        rev_info ri;
        int rv = i + 1 < ch.n ? rev_lookup(ch.certs[i], ch.certs[i + 1], flags & 0x80000000u ? -1 : 10000, &ri) : REV_BAD;      /* CACHE_ONLY */
        u32 bit = rv == REV_GOOD ? 0 : rv == REV_REVOKED ? X509_TRUST_REVOKED : X509_TRUST_REVOCATION_UNKNOWN | (rv == REV_BAD ? 0x01000000u : 0);       /* IS_OFFLINE_REVOCATION */
        k->elem[i].TrustStatus.dwErrorStatus |= bit;
        st |= bit;
    }
    k->simple.TrustStatus.dwErrorStatus = st;
    k->ctx.TrustStatus.dwErrorStatus = st;
    k->ctx.TrustStatus.dwInfoStatus = CERT_TRUST_HAS_PREFERRED_ISSUER;
    k->leaf = c;
    *out = k;
    return TRUE;
}

static void WINAPI CertFreeCertificateChain(const void *p)
{
    chain_t *k = (chain_t *)p;
    if (!k || k->magic != CHAIN_MAGIC) return;
    if (__atomic_sub_fetch(&k->refs, 1, __ATOMIC_SEQ_CST) > 0) return;
    for (DWORD i = 0; i < k->simple.cElement; i++) CertFreeCertificateContext(k->elem[i].pCertContext);
    k->magic = 0;
    proc_free(k);
}
static const void *WINAPI CertDuplicateCertificateChain(const void *p)
{
    chain_t *k = (chain_t *)p;
    if (k && k->magic == CHAIN_MAGIC) __atomic_add_fetch(&k->refs, 1, __ATOMIC_SEQ_CST);
    return p;
}

HRESULT crypt32_x509_error_hr(int e)
{
    switch (e) {
    case X509_OK: return 0;
    case X509_E_UNTRUSTED: return (HRESULT)0x800B0109;
    case X509_E_PARTIAL: return (HRESULT)0x800B010A;
    case X509_E_EXPIRED: return (HRESULT)0x800B0101;
    case X509_E_SIGNATURE: return (HRESULT)0x80096004;
    case X509_E_BASIC_CONSTRAINTS: return (HRESULT)0x80096019;
    case X509_E_USAGE: return (HRESULT)0x800B0110;
    case X509_E_NAME_CONSTRAINTS: return (HRESULT)0x800B0114;
    case X509_E_HOSTNAME: return (HRESULT)0x800B010F;
    case X509_E_EXTENSION: return (HRESULT)0x800B0105;
    case X509_E_REVOKED: return (HRESULT)0x80092010;                  /* CRYPT_E_REVOKED */
    }
    return (HRESULT)0x8009310B;
}
SECURITY_STATUS crypt32_x509_error_sec(int e)
{
    switch (e) {
    case X509_OK: return 0;
    case X509_E_UNTRUSTED: case X509_E_PARTIAL: return 0x80090325;    /* SEC_E_UNTRUSTED_ROOT */
    case X509_E_EXPIRED: return 0x80090328;                           /* SEC_E_CERT_EXPIRED */
    case X509_E_REVOKED: return 0x80092010;
    case X509_E_HOSTNAME: return 0x80090322;                          /* SEC_E_WRONG_PRINCIPAL */
    }
    return 0x80090327;                                                /* SEC_E_CERT_UNKNOWN */
}

typedef struct { DWORD cbSize, dwFlags; void *pvExtraPolicyPara; } POLICY_PARA;
typedef struct { DWORD cbSize, dwError; LONG lChainIndex, lElementIndex; void *pvExtraPolicyStatus; } POLICY_STATUS;
typedef struct { DWORD cbSize, dwAuthType, fdwChecks; wchar *pwszServerName; } SSL_EXTRA_PARA;
#define CERT_CHAIN_POLICY_BASE ((const char *)(u64)1)
#define CERT_CHAIN_POLICY_SSL ((const char *)(u64)4)
#define CERT_CHAIN_POLICY_IGNORE_NOT_TIME_VALID_FLAG 0x7
#define CERT_CHAIN_POLICY_IGNORE_WRONG_USAGE_FLAG 0x20
#define CERT_CHAIN_POLICY_ALLOW_UNKNOWN_CA_FLAG 0x10
#define SECURITY_FLAG_IGNORE_REVOCATION 0x80
#define SECURITY_FLAG_IGNORE_UNKNOWN_CA 0x100
#define SECURITY_FLAG_IGNORE_WRONG_USAGE 0x200
#define SECURITY_FLAG_IGNORE_CERT_CN_INVALID 0x1000
#define SECURITY_FLAG_IGNORE_CERT_DATE_INVALID 0x2000

static BOOL WINAPI CertVerifyCertificateChainPolicy(const char *oid, const void *pchain, const POLICY_PARA *para, POLICY_STATUS *st)
{
    chain_t *k = (chain_t *)pchain;
    if (!k || k->magic != CHAIN_MAGIC || !st) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    st->dwError = 0; st->lChainIndex = -1; st->lElementIndex = -1;
    DWORD flags = para ? para->dwFlags : 0, checks = 0;
    const SSL_EXTRA_PARA *ssl = oid == CERT_CHAIN_POLICY_SSL && para ? para->pvExtraPolicyPara : NULL;
    if (ssl) checks = ssl->fdwChecks;
    u32 s = k->ctx.TrustStatus.dwErrorStatus;
    if ((flags & CERT_CHAIN_POLICY_ALLOW_UNKNOWN_CA_FLAG) || (checks & SECURITY_FLAG_IGNORE_UNKNOWN_CA)) s &= ~(X509_TRUST_UNTRUSTED_ROOT | X509_TRUST_PARTIAL_CHAIN);
    if ((flags & CERT_CHAIN_POLICY_IGNORE_NOT_TIME_VALID_FLAG) || (checks & SECURITY_FLAG_IGNORE_CERT_DATE_INVALID)) s &= ~X509_TRUST_NOT_TIME_VALID;
    if ((flags & CERT_CHAIN_POLICY_IGNORE_WRONG_USAGE_FLAG) || (checks & SECURITY_FLAG_IGNORE_WRONG_USAGE)) s &= ~X509_TRUST_NOT_VALID_FOR_USAGE;
    int e = X509_OK;
    if (s & X509_TRUST_NOT_SIGNATURE_VALID) e = X509_E_SIGNATURE;
    else if (s & X509_TRUST_UNTRUSTED_ROOT) e = X509_E_UNTRUSTED;
    else if (s & X509_TRUST_PARTIAL_CHAIN) e = X509_E_PARTIAL;
    else if (s & X509_TRUST_REVOKED) e = X509_E_REVOKED;
    else if (s & X509_TRUST_NOT_TIME_VALID) e = X509_E_EXPIRED;
    else if (s & X509_TRUST_INVALID_BASIC_CONSTRAINTS) e = X509_E_BASIC_CONSTRAINTS;
    else if (s & X509_TRUST_INVALID_NAME_CONSTRAINTS) e = X509_E_NAME_CONSTRAINTS;
    else if (s & X509_TRUST_NOT_VALID_FOR_USAGE) e = X509_E_USAGE;
    else if (s & X509_TRUST_INVALID_EXTENSION) e = X509_E_EXTENSION;
    if (!e && ssl && ssl->pwszServerName && ssl->pwszServerName[0] && !(checks & SECURITY_FLAG_IGNORE_CERT_CN_INVALID) && ssl->dwAuthType != 1) {
        char *host = w_to_utf8(ssl->pwszServerName, (size_t)-1);
        cctx *leaf = as_ctx(k->leaf);
        if (host && leaf && !x509_match_host(leaf->x, host)) e = X509_E_HOSTNAME;
        proc_free(host);
    }
    if (!e && s & X509_TRUST_REVOCATION_UNKNOWN && !(flags & 0xF00) && !(checks & SECURITY_FLAG_IGNORE_REVOCATION)) {       /* CERT_CHAIN_POLICY_IGNORE_*_REV_UNKNOWN */
        st->dwError = s & 0x01000000 ? 0x80092013 : 0x80092012;          /* CRYPT_E_REVOCATION_OFFLINE, CRYPT_E_NO_REVOCATION_CHECK */
        st->lChainIndex = 0; st->lElementIndex = 0;
    }
    if (e) {
        st->dwError = (DWORD)crypt32_x509_error_hr(e);
        st->lChainIndex = 0;
        st->lElementIndex = e == X509_E_UNTRUSTED || e == X509_E_PARTIAL ? (LONG)k->simple.cElement - 1 : 0;
    }
    return TRUE;
}


/* ---- private keys ------------------------------------------------------------------------------ */
const void *crypt32_ctx_dup(const void *c) { return CertDuplicateCertificateContext(c); }
void crypt32_ctx_free(const void *c) { CertFreeCertificateContext(c); }
tls_privkey *crypt32_ctx_key(const void *p)
{
    cctx *c = as_ctx(p);
    tls_privkey *k = NULL;
    cprop *q;
    if (!c) return NULL;
    if ((q = prop_find(c, PROP_KEY_DER)) != NULL) {
        k = proc_alloc(sizeof *k);
        if (k) { memset(k, 0, sizeof *k); if (privkey_parse(k, q->data, q->len)) { proc_free(k); k = NULL; } }
    } else if ((q = prop_find(c, CERT_KEY_PROV_INFO_PROP_ID)) != NULL) k = key_load((const wchar *)q->data);
    if (k && !privkey_matches(k, c->x)) { privkey_free(k); proc_free(k); k = NULL; }
    return k;
}
static x509 *issuer_of(const cctx *c, const x509 *x)      /* a copy: from what came with the certificate, or from the CA stores */
{
    for (int i = 0; i < c->nextra; i++)
        if (c->extra[i]->subject.n == x->issuer.n && !memcmp(c->extra[i]->subject.p, x->issuer.p, x->issuer.n) && !x509_signed_by(x, c->extra[i])) return x509_new(c->extra[i]->der, c->extra[i]->len);
    x509 *r = NULL;
    for (int m = 0; m < 2 && !r; m++) {
        store *s = open_system("CA", m ? CERT_SYSTEM_STORE_LOCAL_MACHINE : CERT_SYSTEM_STORE_CURRENT_USER);
        for (int i = 0; s && i < s->n && !r; i++) {
            const x509 *y = s->certs[i]->x;
            if (y->subject.n == x->issuer.n && !memcmp(y->subject.p, x->issuer.p, x->issuer.n) && !x509_signed_by(x, y)) r = x509_new(y->der, y->len);
        }
        if (s) CertCloseStore(s, 0);
    }
    return r;
}
int crypt32_ctx_chain(const void *p, x509 **out, int max)
{
    cctx *c = as_ctx(p);
    int n = 0;
    x509 *x = c ? x509_new(c->x->der, c->x->len) : NULL;
    while (x && n < max) {
        out[n++] = x;
        if (x509_self_issued(x)) break;
        x = n < max ? issuer_of(c, x) : NULL;
        if (x && x509_self_issued(x)) { x509_delete(x); x = NULL; }                /* the root: the other side has it, or does not trust it */
    }
    return n;
}

#define CRYPT_EXPORTABLE 1
#define PKCS12_NO_PERSIST_KEY 0x8000
static void *WINAPI PFXImportCertStore(const BLOB *b, const wchar *pw, DWORD flags)
{
    pkcs12 *f = b && b->pbData ? proc_alloc(sizeof *f) : NULL;
    if (!f) { w32_set_error(b && b->pbData ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER); return NULL; }
    int e = pkcs12_parse(f, b->pbData, b->cbData, pw ? pw : u"", w_len(pw));
    if (e) {
        crypt_log("[crypt32] PFX file refused: %s", e == P12_E_PASSWORD ? "wrong password, or damaged" : e == P12_E_UNSUPPORTED ? "written in a way that is not supported (RC2?)" : e == P12_E_NOMEM ? "no memory" : "not a PFX file");
        w32_set_error(e == P12_E_PASSWORD ? 86 : e == P12_E_UNSUPPORTED ? ERROR_NOT_SUPPORTED : e == P12_E_NOMEM ? ERROR_NOT_ENOUGH_MEMORY : 0x8009310B);     /* ERROR_INVALID_PASSWORD; CRYPT_E_ASN1_BADTAG */
        proc_free(f);
        return NULL;
    }
    store *s = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    DWORD err = s ? 0 : ERROR_NOT_ENOUGH_MEMORY;
    for (int i = 0; s && i < f->ncerts && !err; i++) {
        cctx *c = ctx_from_x509(f->certs[i].x);
        f->certs[i].x = NULL;                                                      /* (it belongs to the context) */
        if (!c) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
        const p12_attr *a = &f->certs[i].a;
        c->pub.hCertStore = s;
        for (int k = 0; k < f->nkeys; k++) {
            tls_privkey pk;
            memset(&pk, 0, sizeof pk);
            if (privkey_parse(&pk, f->keys[k].der, f->keys[k].n)) continue;        /* (a kind of key we do not have: the certificate alone) */
            if (privkey_matches(&pk, c->x)) {
                prop_set(c, PROP_KEY_DER, f->keys[k].der, (DWORD)f->keys[k].n);
                if (!a->namen && f->keys[k].a.namen) a = &f->keys[k].a;
                if (!(flags & PKCS12_NO_PERSIST_KEY) && keep_key(c)) err = ERROR_ACCESS_DENIED;
            }
            privkey_free(&pk);
        }
        if (a->namen) prop_set(c, CERT_FRIENDLY_NAME_PROP_ID, a->name, (DWORD)(a->namen + 1) * 2);
        if (a->idn) prop_set(c, CERT_KEY_IDENTIFIER_PROP_ID, a->id, (DWORD)a->idn);
        store_append(s, c);
    }
    for (int i = 0; s && i < s->n; i++) for (int j = 0; j < s->n; j++) if (i != j) crypt32_ctx_add_extra(s->certs[i], &s->certs[j]->x, 1);     /* its issuers are often in the file, too */
    pkcs12_free(f);
    proc_free(f);
    if (err) { if (s) CertCloseStore(s, 0); w32_set_error(err); return NULL; }
    return s;
}
static BOOL WINAPI PFXIsPFXBlob(const BLOB *b)
{
    der_t d = { b ? b->pbData : NULL, b && b->pbData ? b->cbData : 0 }, s, v;
    return d.p && !der_expect(&d, 0x30, &s) && !der_expect(&s, 0x02, &v) && v.n == 1 && v.p[0] == 3 && der_peek(&s) == 0x30;
}
static BOOL WINAPI PFXVerifyPassword(const BLOB *b, const wchar *pw, DWORD flags)
{
    (void)flags;
    pkcs12 *f = b && b->pbData ? proc_alloc(sizeof *f) : NULL;
    if (!f) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    int e = pkcs12_parse(f, b->pbData, b->cbData, pw ? pw : u"", w_len(pw));
    if (!e) pkcs12_free(f);
    proc_free(f);
    if (e) w32_set_error(86);
    return !e;
}

/* an NCRYPT key handle (there are no CryptoAPI containers): CRYPT_ACQUIRE_ALLOW_NCRYPT_KEY_FLAG or stronger must be there */
static BOOL WINAPI CryptAcquireCertificatePrivateKey(const void *p, DWORD flags, void *para, uptr *h, DWORD *spec, BOOL *mine)
{
    (void)para;
    if (!as_ctx(p) || !h) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    *h = 0;
    if (!(flags & 0x70000)) { w32_set_error(0x80090014); return FALSE; }          /* NTE_BAD_PROV_TYPE, as Windows says for keys of a CNG provider */
    if (flags & 1) { w32_set_error(ERROR_NOT_SUPPORTED); return FALSE; }          /* CRYPT_ACQUIRE_CACHE_FLAG */
    tls_privkey *k = crypt32_ctx_key(p);
    if (!k) { w32_set_error(prop_find(as_ctx(p), CERT_KEY_PROV_INFO_PROP_ID) ? 0x80090016 : 0x8009200B); return FALSE; }       /* NTE_BAD_KEYSET, CRYPT_E_NO_KEY_PROPERTY */
    if (!(*h = key_handle(k))) { privkey_free(k); proc_free(k); w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (spec) *spec = 0xFFFFFFFF;                                                  /* CERT_NCRYPT_KEY_SPEC */
    if (mine) *mine = TRUE;
    return TRUE;
}
/* gives a certificate the name of its key if this user has it */
static BOOL WINAPI CryptFindCertificateKeyProvInfo(const void *p, DWORD flags, void *res)
{
    (void)flags; (void)res;
    cctx *c = as_ctx(p);
    if (!c) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    u8 h[32];
    char hex[3];
    wchar name[KEY_NAME_MAX];
    hash_once(hash_get(HASH_SHA256), c->x->spki.p, c->x->spki.n, h);
    for (int i = 0; i < 20; i++) { fmt_snprintf(hex, 3, "%02x", h[i]); name[2 * i] = (u8)hex[0]; name[2 * i + 1] = (u8)hex[1]; }
    name[40] = 0;
    tls_privkey *k = key_load(name);
    if (!k) { w32_set_error(0x80090016); return FALSE; }
    privkey_free(k); proc_free(k);
    prop_set(c, CERT_KEY_PROV_INFO_PROP_ID, name, 82);
    return TRUE;
}

typedef struct { DWORD cbSize; const void *pIssuerCert; } REV_PARA;
typedef struct { DWORD cbSize, dwIndex, dwError, dwReason; } REV_STATUS;
static BOOL WINAPI CertVerifyRevocation(DWORD enc, DWORD type, DWORD n, void **ctx, DWORD flags, const REV_PARA *para, REV_STATUS *st)
{
    (void)enc;
    if (!st || type != 1 || !ctx) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    st->dwIndex = 0; st->dwError = 0; st->dwReason = 0;
    for (DWORD i = 0; i < n; i++) {
        cctx *c = as_ctx(ctx[i]), *is = para && para->cbSize >= 16 ? as_ctx(para->pIssuerCert) : NULL;
        if (!is && i + 1 < n && flags & 1) is = as_ctx(ctx[i + 1]);                /* CERT_VERIFY_REV_CHAIN_FLAG */
        x509 *mine = c && !is ? issuer_of(c, c->x) : NULL;
        const x509 *iss = is ? is->x : mine;
        for (int k = 0; c && !iss && k < crypt32_roots()->n; k++) if (!x509_signed_by(c->x, crypt32_roots()->certs[k])) iss = crypt32_roots()->certs[k];
        rev_info ri;
        memset(&ri, 0, sizeof ri);
        int rv = c && iss ? rev_lookup(c->x, iss, flags & 2 ? -1 : 10000, &ri) : REV_BAD;
        x509_delete(mine);
        if (rv == REV_GOOD) continue;
        st->dwIndex = i; st->dwReason = (DWORD)ri.reason;
        st->dwError = rv == REV_REVOKED ? 0x80092010 : rv == REV_UNKNOWN ? 0x80092012 : 0x80092013;
        w32_set_error(st->dwError);
        return FALSE;
    }
    return TRUE;
}

/* ---- base64 / PEM / hex ------------------------------------------------------------------------------ */
#define CRYPT_STRING_BASE64HEADER 0
#define CRYPT_STRING_BASE64 1
#define CRYPT_STRING_BINARY 2
#define CRYPT_STRING_BASE64REQUESTHEADER 3
#define CRYPT_STRING_HEX 4
#define CRYPT_STRING_BASE64_ANY 6
#define CRYPT_STRING_ANY 7
#define CRYPT_STRING_HEXRAW 12
#define CRYPT_STRING_NOCRLF 0x40000000
#define CRYPT_STRING_NOCR 0x80000000

static BOOL str_to_bin(const char *s, size_t n, DWORD flags, u8 *out, DWORD *len, DWORD *skip, DWORD *fl)
{
    DWORD f = flags & 0xFFFF;
    u8 *tmp = proc_alloc(n + 1);
    int k = -1;
    DWORD used_f = f;
    if (!tmp) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (f == CRYPT_STRING_BASE64HEADER || f == CRYPT_STRING_BASE64_ANY || f == CRYPT_STRING_ANY || f == CRYPT_STRING_BASE64REQUESTHEADER) {
        size_t pos = 0, dl;
        char label[64];
        u8 *der;
        if (pem_next(s, n, &pos, label, sizeof label, &der, &dl) == 0) {
            memcpy(tmp, der, dl); k = (int)dl; proc_free(der); used_f = CRYPT_STRING_BASE64HEADER;
        }
    }
    if (k < 0 && (f == CRYPT_STRING_BASE64 || f == CRYPT_STRING_BASE64_ANY || f == CRYPT_STRING_ANY)) { k = base64_decode(s, n, tmp, n); used_f = CRYPT_STRING_BASE64; }
    if (k < 0 && (f == CRYPT_STRING_HEX || f == CRYPT_STRING_HEXRAW || f == CRYPT_STRING_ANY)) {
        k = 0;
        int hi = -1;
        for (size_t i = 0; i < n; i++) {
            int c = s[i], v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v < 0) { if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue; k = -1; break; }
            if (hi < 0) hi = v; else { tmp[k++] = (u8)(hi << 4 | v); hi = -1; }
        }
        used_f = CRYPT_STRING_HEX;
    }
    if (k < 0 && (f == CRYPT_STRING_BINARY || f == CRYPT_STRING_ANY)) { memcpy(tmp, s, n); k = (int)n; used_f = CRYPT_STRING_BINARY; }
    if (k < 0) { proc_free(tmp); w32_set_error(ERROR_INVALID_DATA); return FALSE; }
    if (skip) *skip = 0;
    if (fl) *fl = used_f;
    BOOL r = give_bytes(tmp, (DWORD)k, out, len);
    proc_free(tmp);
    return r;
}
static BOOL WINAPI CryptStringToBinaryA(const char *s, DWORD n, DWORD flags, u8 *out, DWORD *len, DWORD *skip, DWORD *fl)
{
    if (!s) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    return str_to_bin(s, n ? n : strlen(s), flags, out, len, skip, fl);
}
static BOOL WINAPI CryptStringToBinaryW(const wchar *s, DWORD n, DWORD flags, u8 *out, DWORD *len, DWORD *skip, DWORD *fl)
{
    if (!s) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    char *a = w_to_utf8(s, n ? n : (size_t)-1);
    BOOL r = str_to_bin(a, strlen(a), flags, out, len, skip, fl);
    proc_free(a);
    return r;
}

static BOOL bin_to_str(const u8 *b, DWORD n, DWORD flags, void *out, DWORD *len, int wide)
{
    DWORD f = flags & 0xFFFF;
    int nocr = (flags & (CRYPT_STRING_NOCRLF | CRYPT_STRING_NOCR)) != 0, nolines = (flags & CRYPT_STRING_NOCRLF) != 0;
    size_t cap = (size_t)n * 3 + 128;
    char *t = proc_alloc(cap), *b64 = proc_alloc(cap);
    size_t o = 0;
    if (!t || !b64) { proc_free(t); proc_free(b64); return FALSE; }
    if (f == CRYPT_STRING_BASE64 || f == CRYPT_STRING_BASE64HEADER) {
        base64_encode(b, n, b64, cap, !nolines);
        if (f == CRYPT_STRING_BASE64HEADER) { memcpy(t, "-----BEGIN CERTIFICATE-----", 27); o = 27; t[o++] = nocr ? '\n' : '\r'; if (!nocr) t[o++] = '\n'; }
        for (char *p = b64; *p; p++) {
            if (*p == '\n') { if (nolines) continue; if (!nocr) t[o++] = '\r'; t[o++] = '\n'; }
            else t[o++] = *p;
        }
        if (!nolines) { if (!nocr) t[o++] = '\r'; t[o++] = '\n'; }
        if (f == CRYPT_STRING_BASE64HEADER) { memcpy(t + o, "-----END CERTIFICATE-----", 25); o += 25; if (!nocr) t[o++] = '\r'; t[o++] = '\n'; }
    } else if (f == CRYPT_STRING_HEXRAW || f == CRYPT_STRING_HEX) {
        for (DWORD i = 0; i < n; i++) { fmt_snprintf(t + o, 4, f == CRYPT_STRING_HEX && i ? " %02x" : "%02x", b[i]); o += f == CRYPT_STRING_HEX && i ? 3 : 2; }
        if (!nolines) { if (!nocr) t[o++] = '\r'; t[o++] = '\n'; }
    } else if (f == CRYPT_STRING_BINARY) {
        proc_free(b64);
        BOOL r = give_bytes(b, n, out, len);
        proc_free(t);
        return r;
    } else { proc_free(t); proc_free(b64); w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    t[o] = 0;
    proc_free(b64);
    /* Windows: with out NULL, *len = characters including the NUL; on success, without it */
    BOOL r = TRUE;
    if (!len) r = FALSE;
    else if (!out) *len = (DWORD)o + 1;
    else if (*len < o + 1) { *len = (DWORD)o + 1; w32_set_error(ERROR_MORE_DATA); r = FALSE; }
    else if (wide) { for (size_t i = 0; i <= o; i++) ((wchar *)out)[i] = (u8)t[i]; *len = (DWORD)o; }
    else { memcpy(out, t, o + 1); *len = (DWORD)o; }
    proc_free(t);
    return r;
}
static BOOL WINAPI CryptBinaryToStringA(const u8 *b, DWORD n, DWORD f, char *out, DWORD *len) { return bin_to_str(b, n, f, out, len, 0); }
static BOOL WINAPI CryptBinaryToStringW(const u8 *b, DWORD n, DWORD f, wchar *out, DWORD *len) { return bin_to_str(b, n, f, out, len, 1); }

/* ---- exports --------------------------------------------------------------------------------------- */
#define E(n) { #n, (void *)n }
/* Signed files and messages (PKCS #7 of Authenticode, S/MIME): not taken apart here; they answer as for a file without one. */
static BOOL WINAPI CryptQueryObject(DWORD type, const void *obj, DWORD want, DWORD fmt, DWORD flags, DWORD *enc, DWORD *ct, DWORD *ft, void **store, void **msg, const void **ctx)
{
    (void)type; (void)obj; (void)want; (void)fmt; (void)flags;
    if (enc) *enc = 0;
    if (ct) *ct = 0;
    if (ft) *ft = 0;
    if (store) *store = NULL;
    if (msg) *msg = NULL;
    if (ctx) *ctx = NULL;
    w32_set_error(0x80092009);                   /* CRYPT_E_NO_MATCH */
    return FALSE;
}
static BOOL WINAPI CryptMsgGetParam(void *m, DWORD type, DWORD i, void *d, DWORD *n) { (void)m; (void)type; (void)i; (void)d; (void)n; w32_set_error(0x80091005); return FALSE; }     /* CRYPT_E_INVALID_MSG_TYPE */
static BOOL WINAPI CryptMsgClose(void *m) { (void)m; return TRUE; }

static const export_t crypt32_exports[] = {
    E(CryptQueryObject), E(CryptMsgGetParam), E(CryptMsgClose),
    E(CertCreateCertificateContext), E(CertDuplicateCertificateContext), E(CertFreeCertificateContext),
    E(CertGetCertificateContextProperty), E(CertSetCertificateContextProperty), E(CertEnumCertificateContextProperties), E(CertGetEnhancedKeyUsage), E(CertVerifyTimeValidity), E(CertCompareCertificate), E(CertCompareCertificateName),
    E(CertOpenStore), E(CertOpenSystemStoreW), E(CertOpenSystemStoreA), E(CertCloseStore), E(CertDuplicateStore),
    E(CertEnumCertificatesInStore), E(CertFindCertificateInStore), E(CertAddEncodedCertificateToStore),
    E(CertAddCertificateContextToStore), E(CertDeleteCertificateFromStore),
    E(CertAddStoreToCollection), E(CertRemoveStoreFromCollection), E(CertEnumCRLsInStore), E(CertFreeCRLContext),
    E(CertGetNameStringW), E(CertGetNameStringA), E(CertNameToStrW), E(CertNameToStrA),
    E(CertGetCertificateChain), E(CertFreeCertificateChain), E(CertDuplicateCertificateChain), E(CertVerifyCertificateChainPolicy),
    E(CertCreateCertificateChainEngine), E(CertFreeCertificateChainEngine),
    E(PFXImportCertStore), E(PFXIsPFXBlob), E(PFXVerifyPassword), E(CryptAcquireCertificatePrivateKey), E(CryptFindCertificateKeyProvInfo),
    E(CertVerifyRevocation),
    E(CryptStringToBinaryA), E(CryptStringToBinaryW), E(CryptBinaryToStringA), E(CryptBinaryToStringW),
    { NULL, NULL }
};
USER_DLL(crypt32, "crypt32.dll", crypt32_exports);
