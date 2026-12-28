/*
 * secur32.c - Schannel for programs: the SSPI functions of secur32.dll and
 * sspicli.dll (part of portals.dll) over the Portals TLS engine (net/tls):
 *
 *   AcquireCredentialsHandleA/W (UNISP_NAME, "Schannel", "Default TLS SSP";
 *     SCHANNEL_CRED v4 and SCH_CREDENTIALS v5: enabled protocols TLS 1.2/1.3,
 *     SCH_CRED_MANUAL_CRED_VALIDATION, SCH_CRED_NO_SERVERNAME_CHECK, ALPN in
 *     TLS_PARAMETERS or SECBUFFER_APPLICATION_PROTOCOLS),
 *   InitializeSecurityContextA/W (the handshake token loop: SEC_I_CONTINUE_NEEDED,
 *     SEC_E_INCOMPLETE_MESSAGE, SECBUFFER_EXTRA; ISC_REQ_ALLOCATE_MEMORY; after
 *     ApplyControlToken(SCHANNEL_SHUTDOWN): the close_notify),
 *   AcceptSecurityContext (the server: the credential's first certificate with
 *     its private key from crypt32, its issuers from what came with it or the
 *     CA stores; ASC_REQ_MUTUAL_AUTH asks the client for a certificate; ALPN;
 *     tickets, sealed with a key that lives as long as the credential),
 *   client certificates: the same field of the credential on the other side,
 *   sessions are resumed within one credential handle, as in Schannel
 *     (SCH_CRED_DISABLE_RECONNECTS: not),
 *   QueryContextAttributesA/W (STREAM_SIZES, REMOTE_CERT_CONTEXT, CONNECTION_INFO,
 *     CIPHER_INFO, APPLICATION_PROTOCOL, KEY_INFO, PACKAGE_INFO), EncryptMessage,
 *   DecryptMessage (one record in place; DATA + EXTRA buffers; tickets and key
 *     updates give SEC_E_OK without data; close_notify SEC_I_CONTEXT_EXPIRED),
 *   DeleteSecurityContext, FreeCredentialsHandle, FreeContextBuffer,
 *   ApplyControlToken, QuerySecurityPackageInfoA/W, EnumerateSecurityPackagesA/W,
 *   InitSecurityInterfaceA/W (function tables).
 *
 * By default the server certificate is validated as Schannel does (chain to the
 * Root store of crypt32, name = pszTargetName): failures come back from
 * InitializeSecurityContext as SEC_E_UNTRUSTED_ROOT, SEC_E_CERT_EXPIRED,
 * SEC_E_WRONG_PRINCIPAL... With SCH_CRED_MANUAL_CRED_VALIDATION the program checks
 * (SECPKG_ATTR_REMOTE_CERT_CONTEXT + CertGetCertificateChain + policy).
 */
#include "../../crypt32/user/w32int.h"

typedef struct { uptr lower, upper; } SECHANDLE;
typedef struct { u32 cbBuffer, BufferType; void *pvBuffer; } SECBUFFER;
typedef struct { u32 ulVersion, cBuffers; SECBUFFER *pBuffers; } SECBUFFERDESC;
#define SECBUFFER_EMPTY 0
#define SECBUFFER_DATA 1
#define SECBUFFER_TOKEN 2
#define SECBUFFER_MISSING 4
#define SECBUFFER_EXTRA 5
#define SECBUFFER_STREAM_TRAILER 6
#define SECBUFFER_STREAM_HEADER 7
#define SECBUFFER_ALERT 17
#define SECBUFFER_APPLICATION_PROTOCOLS 18
#define SECBUFFER_ATTRMASK 0xF0000000

#define SEC_E_OK 0
#define SEC_E_INSUFFICIENT_MEMORY 0x80090300
#define SEC_E_INVALID_HANDLE 0x80090301
#define SEC_E_UNSUPPORTED_FUNCTION 0x80090302
#define SEC_E_INTERNAL_ERROR 0x80090304
#define SEC_E_SECPKG_NOT_FOUND 0x80090305
#define SEC_E_INVALID_TOKEN 0x80090308
#define SEC_E_UNKNOWN_CREDENTIALS 0x8009030D
#define SEC_E_NO_CREDENTIALS 0x8009030E
#define SEC_E_MESSAGE_ALTERED 0x8009030F
#define SEC_E_INCOMPLETE_MESSAGE 0x80090318
#define SEC_E_BUFFER_TOO_SMALL 0x80090321
#define SEC_E_ILLEGAL_MESSAGE 0x80090326
#define SEC_E_DECRYPT_FAILURE 0x80090330
#define SEC_E_ALGORITHM_MISMATCH 0x80090331
#define SEC_I_CONTINUE_NEEDED 0x00090312
#define SEC_I_CONTEXT_EXPIRED 0x00090317
#define SEC_E_CONTEXT_EXPIRED 0x80090317
#define SEC_E_INVALID_PARAMETER 0x8009035D

#define SECPKG_CRED_INBOUND 1
#define SECPKG_CRED_OUTBOUND 2
#define ISC_REQ_ALLOCATE_MEMORY 0x100
#define ISC_REQ_EXTENDED_ERROR 0x4000
#define ISC_REQ_STREAM 0x8000
#define ISC_RET_REPLAY_DETECT 0x4
#define ISC_RET_SEQUENCE_DETECT 0x8
#define ISC_RET_CONFIDENTIALITY 0x10
#define ISC_RET_ALLOCATED_MEMORY 0x100
#define ISC_RET_EXTENDED_ERROR 0x4000
#define ISC_RET_STREAM 0x8000

#define SP_PROT_TLS1_2_SERVER 0x400
#define SP_PROT_TLS1_2_CLIENT 0x800
#define SP_PROT_TLS1_3_SERVER 0x1000
#define SP_PROT_TLS1_3_CLIENT 0x2000
#define SCH_CRED_NO_SERVERNAME_CHECK 0x4
#define SCH_CRED_MANUAL_CRED_VALIDATION 0x8
#define SCH_CRED_DISABLE_RECONNECTS 0x80
#define SCHANNEL_SHUTDOWN 1
#define ASC_REQ_MUTUAL_AUTH 0x2
#define ASC_REQ_EXTENDED_ERROR 0x8000
#define ASC_RET_STREAM 0x10000

#define CRED_MAGIC 0x43524544u
#define CTX_MAGIC_S 0x53435458u
typedef struct {
    u32 magic;
    int inbound;
    u32 protocols;                               /* SP_PROT_* enabled (0 = defaults) */
    u32 flags;
    char alpn[128];
    tls_privkey *key;                            /* a server's, or a client certificate's */
    x509 *certs[X509_MAX_CHAIN]; int ncerts;
    volatile int refs;                           /* the handle and its contexts (they may outlive it) */
    u8 ticket_key[32];
    ulock_t lock;
    tls_session *kept[8]; int kept_at;           /* client: sessions to resume */
} cred_t;

typedef struct {
    u32 magic;
    cred_t *cred;
    tls_conn *tls;
    tls_config cfg;
    char *host;
    char alpn[128];
    int server, shutdown_req;
    tls_session *resume;
    int done;
} sctx_t;

static void sec_log(const char *fmt, ...)
{
    char b[200];
    va_list ap;
    va_start(ap, fmt);
    int n = fmt_vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 3) n = (int)sizeof b - 3;
    b[n] = '\n'; b[n + 1] = 0;
    sys_debug(b);
}

static void cred_release(cred_t *c)
{
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_SEQ_CST)) return;
    for (int i = 0; i < c->ncerts; i++) x509_delete(c->certs[i]);
    for (int i = 0; i < 8; i++) if (c->kept[i]) tls_session_free(c->kept[i]);
    if (c->key) { privkey_free(c->key); proc_free(c->key); }
    tls_wipe(c, sizeof *c);
    proc_free(c);
}
static void keep_session(void *ctx, tls_session *s)
{
    cred_t *c = ctx;
    ulock(&c->lock);
    tls_session *old = c->kept[c->kept_at];
    c->kept[c->kept_at] = s;
    c->kept_at = (c->kept_at + 1) % 8;
    uunlock(&c->lock);
    if (old) tls_session_free(old);
}
static tls_session *take_session(cred_t *c, const char *host)
{
    tls_session *r = NULL;
    ulock(&c->lock);
    for (int i = 0; i < 8 && !r; i++) if (c->kept[i] && !strcmp(c->kept[i]->name, host)) { r = c->kept[i]; c->kept[i] = NULL; }
    uunlock(&c->lock);
    if (r && !tls_session_usable(r)) { tls_session_free(r); r = NULL; }
    return r;
}

static cred_t *get_cred(const SECHANDLE *h) { cred_t *c = h ? (cred_t *)h->lower : NULL; return c && h->upper == CRED_MAGIC && c->magic == CRED_MAGIC ? c : NULL; }
static sctx_t *get_ctx(const SECHANDLE *h) { sctx_t *c = h ? (sctx_t *)h->lower : NULL; return c && h->upper == CTX_MAGIC_S && c->magic == CTX_MAGIC_S ? c : NULL; }

static int is_schannel(const char *p)
{
    static const char *names[] = { "Microsoft Unified Security Protocol Provider", "Schannel", "Microsoft TLS 1.0", "Default TLS SSP",
                                   "Microsoft SSL 3.0", "Microsoft SSL 2.0", "Microsoft PCT 1.0" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!stricmp_(p, names[i])) return 1;
    return 0;
}

/* ALPN from wire format (len-prefixed names) to "a,b" */
static void alpn_from_wire(const u8 *p, size_t n, char *out, size_t max)
{
    size_t o = 0;
    for (size_t i = 0; i < n; ) {
        size_t l = p[i++];
        if (i + l > n) break;
        if (o && o + 1 < max) out[o++] = ',';
        for (size_t k = 0; k < l && o + 1 < max; k++) out[o++] = (char)p[i + k];
        i += l;
    }
    out[o] = 0;
}

typedef struct { u16 Length, MaximumLength; wchar *Buffer; } UNICODE_STRING_T;
static SECURITY_STATUS acquire(const char *pkg, u32 use, const void *auth, SECHANDLE *out, u64 *expiry)
{
    if (!pkg || !is_schannel(pkg)) return SEC_E_SECPKG_NOT_FOUND;
    if (!out) return SEC_E_INVALID_PARAMETER;
    cred_t *c = proc_alloc(sizeof *c);
    if (!c) return SEC_E_INSUFFICIENT_MEMORY;
    memset(c, 0, sizeof *c);
    c->magic = CRED_MAGIC;
    c->refs = 1;
    c->inbound = (use & SECPKG_CRED_INBOUND) != 0;
    if (auth) {
        const u8 *a = auth;
        u32 ver = ld32le(a);
        const void *const *pacred = NULL;
        u32 ncred = 0;
        if (ver == 4 || ver == 3 || ver == 2 || ver == 1) {            /* SCHANNEL_CRED */
            ncred = ld32le(a + 4);
            pacred = *(const void *const *const *)(a + 8);
            c->protocols = ld32le(a + 56);
            c->flags = ld32le(a + 72);
        } else if (ver == 5) {                                      /* SCH_CREDENTIALS */
            ncred = ld32le(a + 8);
            pacred = *(const void *const *const *)(a + 16);
            c->flags = ld32le(a + 52);
            u32 nparams = ld32le(a + 56);
            const u8 *params = *(const u8 *const *)(a + 64);
            u32 disabled = 0;
            for (u32 i = 0; params && i < nparams; i++) {
                const u8 *tp = params + i * 40;                     /* TLS_PARAMETERS */
                u32 nal = ld32le(tp);
                const UNICODE_STRING_T *ids = *(const UNICODE_STRING_T *const *)(tp + 8);
                disabled |= ld32le(tp + 16);
                for (u32 k = 0; ids && k < nal; k++) {
                    size_t o = strlen(c->alpn);
                    if (o && o + 1 < sizeof c->alpn) c->alpn[o++] = ',';
                    for (u32 j = 0; j < ids[k].Length / 2u && o + 1 < sizeof c->alpn; j++) c->alpn[o++] = (char)ids[k].Buffer[j];
                    c->alpn[o] = 0;
                }
            }
            if (disabled) c->protocols = (SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT | SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_3_SERVER) & ~disabled;
        }
        if (ncred && pacred && pacred[0]) {      /* (the first one; Schannel servers can choose among several) */
            c->ncerts = crypt32_ctx_chain(pacred[0], c->certs, X509_MAX_CHAIN);
            c->key = crypt32_ctx_key(pacred[0]);
            if (!c->ncerts || !c->key) {
                sec_log("[schannel] the certificate has no private key that this user can use");
                cred_release(c);
                return SEC_E_UNKNOWN_CREDENTIALS;
            }
        }
    }
    if (c->inbound) tls_random(c->ticket_key, sizeof c->ticket_key);
    out->lower = (uptr)c; out->upper = CRED_MAGIC;
    if (expiry) *expiry = 0x7FFFFFFFFFFFFFFFull;
    return SEC_E_OK;
}

static SECURITY_STATUS WINAPI AcquireCredentialsHandleW(const wchar *principal, const wchar *pkg, u32 use, void *logon, void *auth,
                                                         void *getkey, void *getkeyarg, SECHANDLE *out, u64 *expiry)
{
    (void)principal; (void)logon; (void)getkey; (void)getkeyarg;
    char *p = w_to_utf8(pkg, (size_t)-1);
    SECURITY_STATUS r = acquire(p, use, auth, out, expiry);
    proc_free(p);
    return r;
}
static SECURITY_STATUS WINAPI AcquireCredentialsHandleA(const char *principal, const char *pkg, u32 use, void *logon, void *auth,
                                                         void *getkey, void *getkeyarg, SECHANDLE *out, u64 *expiry)
{
    (void)principal; (void)logon; (void)getkey; (void)getkeyarg;
    return acquire(pkg, use, auth, out, expiry);
}

static SECURITY_STATUS WINAPI FreeCredentialsHandle(SECHANDLE *h)
{
    cred_t *c = get_cred(h);
    if (!c) return SEC_E_INVALID_HANDLE;
    c->magic = 0;
    cred_release(c);
    return SEC_E_OK;
}

static SECURITY_STATUS WINAPI FreeContextBuffer(void *p) { if (p) proc_free(p); return SEC_E_OK; }

/* the pending TLS output into the output token */
static SECURITY_STATUS give_token(sctx_t *x, u32 req, SECBUFFERDESC *out)
{
    size_t n;
    const u8 *p = tls_output(x->tls, &n);
    SECBUFFER *b = NULL;
    for (u32 i = 0; out && i < out->cBuffers; i++) if ((out->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_TOKEN) { b = &out->pBuffers[i]; break; }
    if (!b) { if (n) return SEC_E_INVALID_TOKEN; return SEC_E_OK; }
    if (req & ISC_REQ_ALLOCATE_MEMORY) {
        b->pvBuffer = n ? proc_alloc(n) : NULL;
        if (n && !b->pvBuffer) return SEC_E_INSUFFICIENT_MEMORY;
    } else if (b->cbBuffer < n) return SEC_E_BUFFER_TOO_SMALL;
    if (n) memcpy(b->pvBuffer, p, n);
    b->cbBuffer = (u32)n;
    tls_output_done(x->tls, n);
    return SEC_E_OK;
}

static SECURITY_STATUS tls_error_status(sctx_t *x, int r)
{
    const x509_chain *ch = tls_verify_result(x->tls);
    if (r == TLS_E_CERT && ch && ch->error) {
        sec_log("[schannel] %s: %s certificate refused: %s", x->host ? x->host : "?", x->server ? "client" : "server", x509_error_names[ch->error]);
        return crypt32_x509_error_sec(ch->error);
    }
    int sent, a = tls_last_alert(x->tls, &sent);
    sec_log("[schannel] %s: handshake failed: %s (alert %d %s)", x->host ? x->host : "?", tls_error_name(r), a, sent ? "sent" : "received");
    switch (r) {
    case TLS_E_CERT: return 0x80090327;          /* SEC_E_CERT_UNKNOWN */
    case TLS_E_BAD_MAC: return SEC_E_DECRYPT_FAILURE;
    case TLS_E_HANDSHAKE: case TLS_E_VERSION: case TLS_E_ALPN: return SEC_E_ALGORITHM_MISMATCH;
    case TLS_E_NOMEM: return SEC_E_INSUFFICIENT_MEMORY;
    case TLS_E_INTERNAL: return SEC_E_INTERNAL_ERROR;
    }
    return SEC_E_ILLEGAL_MESSAGE;
}

static void set_extra(SECBUFFERDESC *in, size_t left)
{
    if (!in) return;
    for (u32 i = 1; i < in->cBuffers; i++)
        if ((in->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_EMPTY) {
            if (left) { in->pBuffers[i].BufferType = SECBUFFER_EXTRA; in->pBuffers[i].cbBuffer = (u32)left; }
            return;
        }
}

/* ALPN in an input buffer */
static void read_alpn(sctx_t *x, const SECBUFFERDESC *in)
{
    for (u32 i = 0; in && i < in->cBuffers; i++)
        if ((in->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_APPLICATION_PROTOCOLS && in->pBuffers[i].cbBuffer >= 7) {
            const u8 *p = in->pBuffers[i].pvBuffer;
            u32 total = ld32le(p), max = in->pBuffers[i].cbBuffer;
            for (u32 off = 4; off + 6 <= max && off - 4 + 6 <= total; ) {
                u32 ext = ld32le(p + off);
                u32 ls = (u32)(p[off + 4] | p[off + 5] << 8);
                if (ls > max - off - 6) break;
                if (ext == 2) alpn_from_wire(p + off + 6, ls, x->alpn, sizeof x->alpn);
                off += 6 + ls;
            }
        }
}
static sctx_t *new_ctx(cred_t *c)
{
    sctx_t *x = proc_alloc(sizeof *x);
    if (!x) return NULL;
    memset(x, 0, sizeof *x);
    x->magic = CTX_MAGIC_S;
    x->cred = c;
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_SEQ_CST);
    memcpy(x->alpn, c->alpn, sizeof x->alpn);
    if (c->key) { x->cfg.certs = c->certs; x->cfg.ncerts = c->ncerts; x->cfg.key = c->key; }
    return x;
}
static void free_ctx(sctx_t *x)
{
    x->magic = 0;
    tls_conn_free(x->tls);
    if (x->resume) tls_session_free(x->resume);
    proc_free(x->host);
    cred_release(x->cred);
    proc_free(x);
}
static SECURITY_STATUS step(sctx_t *x, u32 req, SECBUFFERDESC *in, SECBUFFERDESC *out);

static SECURITY_STATUS isc(SECHANDLE *hcred, SECHANDLE *hctx, const char *target, u32 req, SECBUFFERDESC *in,
                           SECHANDLE *newctx, SECBUFFERDESC *out, u32 *attrs, u64 *expiry)
{
    sctx_t *x = get_ctx(hctx);
    u32 ret_attrs = ISC_RET_REPLAY_DETECT | ISC_RET_SEQUENCE_DETECT | ISC_RET_CONFIDENTIALITY | ISC_RET_STREAM |
                    (req & ISC_REQ_ALLOCATE_MEMORY ? ISC_RET_ALLOCATED_MEMORY : 0) | (req & ISC_REQ_EXTENDED_ERROR ? ISC_RET_EXTENDED_ERROR : 0);
    if (attrs) *attrs = ret_attrs;
    if (expiry) *expiry = 0x7FFFFFFFFFFFFFFFull;
    if (!x) {                                    /* the first call: a new context and the ClientHello */
        if (hctx && hctx->lower) return SEC_E_INVALID_HANDLE;
        cred_t *c = get_cred(hcred);
        if (!c) return SEC_E_INVALID_HANDLE;
        if (c->inbound) return SEC_E_NO_CREDENTIALS;
        x = new_ctx(c);
        if (!x) return SEC_E_INSUFFICIENT_MEMORY;
        x->host = target && *target ? str_dup(target) : NULL;
        read_alpn(x, in);
        x->cfg.server_name = x->host;
        x->cfg.alpn = x->alpn[0] ? x->alpn : NULL;
        x->cfg.verify = c->flags & SCH_CRED_MANUAL_CRED_VALIDATION ? TLS_VERIFY_NONE : TLS_VERIFY_CHAIN;
        x->cfg.no_host_check = (c->flags & SCH_CRED_NO_SERVERNAME_CHECK) || !x->host;
        x->cfg.roots = x->cfg.verify ? crypt32_roots() : NULL;
        u32 p = c->protocols;
        if (p && (p & (SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT))) {
            x->cfg.min_version = p & SP_PROT_TLS1_2_CLIENT ? TLS_V12 : TLS_V13;
            x->cfg.max_version = p & SP_PROT_TLS1_3_CLIENT ? TLS_V13 : TLS_V12;
        }
        if (x->host && !(c->flags & SCH_CRED_DISABLE_RECONNECTS)) {
            x->resume = take_session(c, x->host);
            x->cfg.resume = x->resume;
            x->cfg.new_session = keep_session; x->cfg.cb_ctx = c;
        }
        x->tls = tls_new(&x->cfg);
        if (!x->tls) { free_ctx(x); return SEC_E_INSUFFICIENT_MEMORY; }
        tls_start(x->tls);
        if (newctx) { newctx->lower = (uptr)x; newctx->upper = CTX_MAGIC_S; }
        SECURITY_STATUS r = give_token(x, req, out);
        return r ? r : SEC_I_CONTINUE_NEEDED;
    }
    if (newctx && newctx != hctx) *newctx = *hctx;
    return step(x, req, in, out);
}

/* the handshake goes on with what the other side sent (client and server; req: with the client's flags) */
static SECURITY_STATUS step(sctx_t *x, u32 req, SECBUFFERDESC *in, SECBUFFERDESC *out)
{
    if (x->done) {                               /* after the handshake: only the shutdown token */
        if (x->shutdown_req) { tls_close_notify(x->tls); x->shutdown_req = 0; }
        SECURITY_STATUS r = give_token(x, req, out);
        return r ? r : SEC_E_OK;
    }
    SECBUFFER *tok = NULL;
    for (u32 i = 0; in && i < in->cBuffers; i++) if ((in->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_TOKEN) { tok = &in->pBuffers[i]; break; }
    if (!tok || !tok->pvBuffer) return SEC_E_INVALID_TOKEN;
    size_t used;
    int r = tls_feed(x->tls, tok->pvBuffer, tok->cbBuffer, &used);
    if (r < 0) {
        SECURITY_STATUS e = tls_error_status(x, r);
        if (req & ISC_REQ_EXTENDED_ERROR) give_token(x, req, out);
        else { size_t n; tls_output(x->tls, &n); tls_output_done(x->tls, n); }
        return e;
    }
    size_t pending;
    tls_output(x->tls, &pending);
    if (!used && !pending && r != TLS_DONE) {
        for (u32 i = 1; in && i < in->cBuffers; i++)
            if ((in->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_EMPTY) { in->pBuffers[i].BufferType = SECBUFFER_MISSING; in->pBuffers[i].cbBuffer = 0; break; }
        return SEC_E_INCOMPLETE_MESSAGE;
    }
    set_extra(in, tok->cbBuffer - used);
    SECURITY_STATUS g = give_token(x, req, out);
    if (g) return g;
    if (r == TLS_DONE) {
        x->done = 1;
        tls_info inf;
        tls_get_info(x->tls, &inf);
        sec_log("[schannel] %s: %s %s %s%s%s%s", x->server ? "server" : x->host ? x->host : "?", inf.version == TLS_V13 ? "TLS 1.3" : "TLS 1.2", inf.suite_name,
                inf.group_name, inf.alpn[0] ? " ALPN " : "", inf.alpn, inf.resumed ? ", resumed" : "");
        return SEC_E_OK;
    }
    return SEC_I_CONTINUE_NEEDED;
}

static SECURITY_STATUS WINAPI InitializeSecurityContextW(SECHANDLE *cred, SECHANDLE *ctx, const wchar *target, u32 req, u32 r1, u32 rep,
                                                          SECBUFFERDESC *in, u32 r2, SECHANDLE *newctx, SECBUFFERDESC *out, u32 *attrs, u64 *exp)
{
    (void)r1; (void)rep; (void)r2;
    char *t = target ? w_to_utf8(target, (size_t)-1) : NULL;
    SECURITY_STATUS r = isc(cred, ctx, t, req, in, newctx, out, attrs, exp);
    proc_free(t);
    return r;
}
static SECURITY_STATUS WINAPI InitializeSecurityContextA(SECHANDLE *cred, SECHANDLE *ctx, const char *target, u32 req, u32 r1, u32 rep,
                                                          SECBUFFERDESC *in, u32 r2, SECHANDLE *newctx, SECBUFFERDESC *out, u32 *attrs, u64 *exp)
{
    (void)r1; (void)rep; (void)r2;
    return isc(cred, ctx, target, req, in, newctx, out, attrs, exp);
}

static SECURITY_STATUS WINAPI AcceptSecurityContext(SECHANDLE *cred, SECHANDLE *ctx, SECBUFFERDESC *in, u32 req, u32 rep,
                                                     SECHANDLE *newctx, SECBUFFERDESC *out, u32 *attrs, u64 *exp)
{
    (void)rep;
    sctx_t *x = get_ctx(ctx);
    /* the same meaning in other bits than on the client's side */
    u32 creq = (req & ISC_REQ_ALLOCATE_MEMORY) | (req & ASC_REQ_EXTENDED_ERROR ? ISC_REQ_EXTENDED_ERROR : 0);
    if (attrs) *attrs = ISC_RET_REPLAY_DETECT | ISC_RET_SEQUENCE_DETECT | ISC_RET_CONFIDENTIALITY | ASC_RET_STREAM | (req & (ISC_REQ_ALLOCATE_MEMORY | ASC_REQ_EXTENDED_ERROR));
    if (exp) *exp = 0x7FFFFFFFFFFFFFFFull;
    if (x) {
        if (!x->server) return SEC_E_INVALID_HANDLE;
        if (newctx && newctx != ctx) *newctx = *ctx;
        SECURITY_STATUS r = step(x, creq, in, out);
        if (attrs && x->done) { x509 *const *pc; if (tls_peer_certs(x->tls, &pc)) *attrs |= ASC_REQ_MUTUAL_AUTH; }
        return r;
    }
    if (ctx && ctx->lower) return SEC_E_INVALID_HANDLE;
    cred_t *c = get_cred(cred);
    if (!c) return SEC_E_INVALID_HANDLE;
    if (!c->inbound || !c->key) return SEC_E_NO_CREDENTIALS;
    if (!newctx) return SEC_E_INVALID_PARAMETER;
    if (!(x = new_ctx(c))) return SEC_E_INSUFFICIENT_MEMORY;
    x->server = x->cfg.server = 1;
    read_alpn(x, in);
    x->cfg.alpn = x->alpn[0] ? x->alpn : NULL;
    x->cfg.client_cert = (req & ASC_REQ_MUTUAL_AUTH) != 0;       /* asked for; a client without one gets in, and the program sees that there is none */
    x->cfg.verify = x->cfg.client_cert && !(c->flags & SCH_CRED_MANUAL_CRED_VALIDATION) ? TLS_VERIFY_CHAIN : TLS_VERIFY_NONE;
    x->cfg.roots = x->cfg.verify ? crypt32_roots() : NULL;
    x->cfg.ticket_key = c->flags & SCH_CRED_DISABLE_RECONNECTS ? NULL : c->ticket_key;
    u32 p = c->protocols;
    if (p & (SP_PROT_TLS1_2_SERVER | SP_PROT_TLS1_3_SERVER)) {
        x->cfg.min_version = p & SP_PROT_TLS1_2_SERVER ? TLS_V12 : TLS_V13;
        x->cfg.max_version = p & SP_PROT_TLS1_3_SERVER ? TLS_V13 : TLS_V12;
    }
    if (!(x->tls = tls_new(&x->cfg))) { free_ctx(x); return SEC_E_INSUFFICIENT_MEMORY; }
    SECURITY_STATUS r = step(x, creq, in, out);
    if (r != SEC_E_OK && r != SEC_I_CONTINUE_NEEDED) {           /* nothing to go on with (not enough bytes yet: the program calls again without a context) */
        free_ctx(x);
        newctx->lower = newctx->upper = 0;
        return r;
    }
    newctx->lower = (uptr)x; newctx->upper = CTX_MAGIC_S;
    return r;
}

static SECURITY_STATUS WINAPI DeleteSecurityContext(SECHANDLE *h)
{
    sctx_t *x = get_ctx(h);
    if (!x) return SEC_E_INVALID_HANDLE;
    free_ctx(x);
    h->lower = 0;
    return SEC_E_OK;
}

static SECURITY_STATUS WINAPI ApplyControlToken(SECHANDLE *h, SECBUFFERDESC *in)
{
    sctx_t *x = get_ctx(h);
    if (!x) return SEC_E_INVALID_HANDLE;
    for (u32 i = 0; in && i < in->cBuffers; i++)
        if ((in->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == SECBUFFER_TOKEN && in->pBuffers[i].cbBuffer >= 4 &&
            ld32le(in->pBuffers[i].pvBuffer) == SCHANNEL_SHUTDOWN) {
            x->shutdown_req = 1;
            x->done = 1;
            return SEC_E_OK;
        }
    return SEC_E_UNSUPPORTED_FUNCTION;
}

/* ---- attributes ------------------------------------------------------------------------------ */
#define SECPKG_ATTR_SIZES 0
#define SECPKG_ATTR_STREAM_SIZES 4
#define SECPKG_ATTR_KEY_INFO 5
#define SECPKG_ATTR_PACKAGE_INFO 10
#define SECPKG_ATTR_NEGOTIATION_INFO 12
#define SECPKG_ATTR_APPLICATION_PROTOCOL 35
#define SECPKG_ATTR_REMOTE_CERT_CONTEXT 0x53
#define SECPKG_ATTR_CONNECTION_INFO 0x5a
#define SECPKG_ATTR_CIPHER_INFO 0x64
#define CALG_AES_128 0x660e
#define CALG_AES_256 0x6610
#define CALG_SHA_256 0x800c
#define CALG_SHA_384 0x800d
#define CALG_ECDH_EPHEM 0xae06

typedef struct { u32 fCapabilities; u16 wVersion, wRPCID; u32 cbMaxToken; void *Name, *Comment; } PKGINFO;
static void *package_info(int wide)
{
    static const char name[] = "Microsoft Unified Security Protocol Provider", comment[] = "Schannel Security Package (Portals TLS)";
    size_t nl = sizeof name, cl = sizeof comment, cs = wide ? 2 : 1;
    u8 *b = proc_alloc(sizeof(PKGINFO) + (nl + cl) * cs);
    if (!b) return NULL;
    PKGINFO *p = (PKGINFO *)b;
    p->fCapabilities = 0x107B3;                  /* integrity, privacy, connection, multi-required, extended error, impersonation... */
    p->wVersion = 1; p->wRPCID = 14;             /* UNISP_RPC_ID */
    p->cbMaxToken = 24576;
    u8 *s = b + sizeof(PKGINFO);
    p->Name = s;
    for (size_t i = 0; i < nl; i++) { if (wide) ((wchar *)s)[i] = (u8)name[i]; else s[i] = (u8)name[i]; }
    s += nl * cs;
    p->Comment = s;
    for (size_t i = 0; i < cl; i++) { if (wide) ((wchar *)s)[i] = (u8)comment[i]; else s[i] = (u8)comment[i]; }
    return p;
}

static SECURITY_STATUS query_attr(SECHANDLE *h, u32 attr, void *buf, int wide)
{
    sctx_t *x = get_ctx(h);
    if (!x) return SEC_E_INVALID_HANDLE;
    if (!buf) return SEC_E_INVALID_PARAMETER;
    tls_info inf;
    tls_get_info(x->tls, &inf);
    u8 *o = buf;
    switch (attr) {
    case SECPKG_ATTR_STREAM_SIZES:
        if (!tls_handshake_done(x->tls)) return SEC_E_INVALID_HANDLE;
        st32le(o, (u32)tls_header_size(x->tls)); st32le(o + 4, (u32)tls_trailer_size(x->tls));
        st32le(o + 8, TLS_MAX_PLAIN); st32le(o + 12, 4); st32le(o + 16, 16);
        return SEC_E_OK;
    case SECPKG_ATTR_SIZES:
        st32le(o, 0); st32le(o + 4, 0); st32le(o + 8, 16); st32le(o + 12, 0);
        return SEC_E_OK;
    case SECPKG_ATTR_REMOTE_CERT_CONTEXT: {
        x509 *const *certs;
        int n = tls_peer_certs(x->tls, &certs);
        if (!n) return SEC_E_NO_CREDENTIALS;
        const void *cc = crypt32_ctx_new(certs[0]->der, certs[0]->len);
        if (!cc) return SEC_E_INSUFFICIENT_MEMORY;
        crypt32_ctx_add_extra(cc, certs + 1, n - 1);
        *(const void **)buf = cc;
        return SEC_E_OK;
    }
    case SECPKG_ATTR_CONNECTION_INFO:
        st32le(o, (inf.version == TLS_V13 ? SP_PROT_TLS1_3_CLIENT : SP_PROT_TLS1_2_CLIENT) >> x->server);
        st32le(o + 4, inf.aead == 1 ? (inf.cipher_bits == 128 ? CALG_AES_128 : CALG_AES_256) : 0);
        st32le(o + 8, (u32)inf.cipher_bits);
        st32le(o + 12, inf.hash == HASH_SHA384 ? CALG_SHA_384 : CALG_SHA_256);
        st32le(o + 16, inf.hash == HASH_SHA384 ? 384 : 256);
        st32le(o + 20, CALG_ECDH_EPHEM);
        st32le(o + 24, inf.group == 0x18 ? 384 : inf.group == 0x17 ? 256 : 255);
        return SEC_E_OK;
    case SECPKG_ATTR_APPLICATION_PROTOCOL: {
        memset(buf, 0, 4 + 4 + 1 + 255);
        size_t l = strlen(inf.alpn);
        st32le(o, l ? 1 : 0);                     /* SecApplicationProtocolNegotiationStatus_Success */
        st32le(o + 4, 2);                         /* SecApplicationProtocolNegotiationExt_ALPN */
        o[8] = (u8)l;
        memcpy(o + 9, inf.alpn, l);
        return SEC_E_OK;
    }
    case SECPKG_ATTR_CIPHER_INFO: {
        /* SecPkgContext_CipherInfo: dwVersion, dwProtocol, dwCipherSuite, dwBaseCipherSuite, szCipherSuite[64], szCipher[64],
           dwCipherLen, dwCipherBlockLen, szHash[64], dwHashLen, szExchange[64], dwMinExchangeLen, dwMaxExchangeLen, szCertificate[64], dwKeyType */
        memset(buf, 0, 16 + 128 * 2 + 8 + 128 + 4 + 128 + 8 + 128 + 4);
        st32le(o, 1); st32le(o + 4, (inf.version == TLS_V13 ? SP_PROT_TLS1_3_CLIENT : SP_PROT_TLS1_2_CLIENT) >> x->server);
        st32le(o + 8, inf.suite); st32le(o + 12, inf.suite);
        wchar *w = (wchar *)(o + 16);
        for (int i = 0; inf.suite_name && inf.suite_name[i] && i < 63; i++) w[i] = (u8)inf.suite_name[i];
        const char *ciph = inf.aead == 2 ? "CHACHA20_POLY1305" : inf.cipher_bits == 128 ? "AES" : "AES";
        w = (wchar *)(o + 16 + 128);
        for (int i = 0; ciph[i]; i++) w[i] = (u8)ciph[i];
        st32le(o + 16 + 256, (u32)inf.cipher_bits); st32le(o + 16 + 260, 16);
        w = (wchar *)(o + 16 + 264);
        const char *hn = inf.hash == HASH_SHA384 ? "SHA384" : "SHA256";
        for (int i = 0; hn[i]; i++) w[i] = (u8)hn[i];
        st32le(o + 16 + 264 + 128, inf.hash == HASH_SHA384 ? 384 : 256);
        w = (wchar *)(o + 16 + 264 + 132);
        const char *ex = "ECDHE";
        for (int i = 0; ex[i]; i++) w[i] = (u8)ex[i];
        st32le(o + 16 + 264 + 260, 255); st32le(o + 16 + 264 + 264, 384);
        return SEC_E_OK;
    }
    case SECPKG_ATTR_KEY_INFO: {
        /* SecPkgContext_KeyInfo: sSignatureAlgorithmName, sEncryptAlgorithmName, KeySize, SignatureAlgorithm, EncryptAlgorithm */
        const char *sig = (inf.sigscheme >> 8) == 8 ? "RSA-PSS" : (inf.sigscheme & 0xFF) == 3 ? "ECDSA" : "RSA";
        const char *enc = inf.aead == 2 ? "CHACHA20-POLY1305" : inf.cipher_bits == 128 ? "AES-128-GCM" : "AES-256-GCM";
        void *s1, *s2;
        if (wide) { s1 = utf8_to_w(sig, (size_t)-1); s2 = utf8_to_w(enc, (size_t)-1); }
        else { s1 = str_dup(sig); s2 = str_dup(enc); }
        ((void **)o)[0] = s1; ((void **)o)[1] = s2;
        o += 2 * sizeof(void *);
        st32le(o, (u32)inf.cipher_bits);
        st32le(o + 4, 0); st32le(o + 8, inf.aead == 1 ? (inf.cipher_bits == 128 ? CALG_AES_128 : CALG_AES_256) : 0);
        return SEC_E_OK;
    }
    case SECPKG_ATTR_PACKAGE_INFO:
    case SECPKG_ATTR_NEGOTIATION_INFO:
        *(void **)buf = package_info(wide);
        if (attr == SECPKG_ATTR_NEGOTIATION_INFO) st32le(o + 8, 0);   /* SECPKG_NEGOTIATION_COMPLETE */
        return SEC_E_OK;
    }
    return SEC_E_UNSUPPORTED_FUNCTION;
}
static SECURITY_STATUS WINAPI QueryContextAttributesW(SECHANDLE *h, u32 a, void *b) { return query_attr(h, a, b, 1); }
static SECURITY_STATUS WINAPI QueryContextAttributesA(SECHANDLE *h, u32 a, void *b) { return query_attr(h, a, b, 0); }
static SECURITY_STATUS WINAPI QueryCredentialsAttributesW(SECHANDLE *h, u32 a, void *b)
{
    (void)a; (void)b;
    return get_cred(h) ? SEC_E_UNSUPPORTED_FUNCTION : SEC_E_INVALID_HANDLE;
}
static SECURITY_STATUS WINAPI SetContextAttributesW(SECHANDLE *h, u32 a, void *b, u32 n)
{
    (void)a; (void)b; (void)n;
    return get_ctx(h) ? SEC_E_UNSUPPORTED_FUNCTION : SEC_E_INVALID_HANDLE;
}

/* ---- messages ---------------------------------------------------------------------------------- */
static SECBUFFER *find_buf(SECBUFFERDESC *d, u32 type)
{
    for (u32 i = 0; d && i < d->cBuffers; i++) if ((d->pBuffers[i].BufferType & ~SECBUFFER_ATTRMASK) == type) return &d->pBuffers[i];
    return NULL;
}

static SECURITY_STATUS WINAPI EncryptMessage(SECHANDLE *h, u32 qop, SECBUFFERDESC *msg, u32 seq)
{
    (void)qop; (void)seq;
    sctx_t *x = get_ctx(h);
    if (!x) return SEC_E_INVALID_HANDLE;
    if (!tls_handshake_done(x->tls)) return SEC_E_CONTEXT_EXPIRED;
    SECBUFFER *hd = find_buf(msg, SECBUFFER_STREAM_HEADER), *dt = find_buf(msg, SECBUFFER_DATA), *tr = find_buf(msg, SECBUFFER_STREAM_TRAILER);
    if (!hd || !dt || !tr) return SEC_E_INVALID_TOKEN;
    if (hd->cbBuffer < tls_header_size(x->tls) || tr->cbBuffer < tls_trailer_size(x->tls)) return SEC_E_BUFFER_TOO_SMALL;
    if (dt->cbBuffer > TLS_MAX_PLAIN) return SEC_E_INVALID_PARAMETER;
    size_t tl;
    if (tls_seal_parts(x->tls, hd->pvBuffer, dt->pvBuffer, dt->cbBuffer, tr->pvBuffer, &tl)) return SEC_E_CONTEXT_EXPIRED;
    hd->cbBuffer = (u32)tls_header_size(x->tls);
    tr->cbBuffer = (u32)tl;
    return SEC_E_OK;
}

static SECURITY_STATUS WINAPI DecryptMessage(SECHANDLE *h, SECBUFFERDESC *msg, u32 seq, u32 *qop)
{
    (void)seq;
    if (qop) *qop = 0;
    sctx_t *x = get_ctx(h);
    if (!x) return SEC_E_INVALID_HANDLE;
    SECBUFFER *dt = find_buf(msg, SECBUFFER_DATA);
    if (!dt || !dt->pvBuffer || msg->cBuffers < 4) return SEC_E_INVALID_TOKEN;
    u8 *base = dt->pvBuffer;
    size_t len = dt->cbBuffer, used;
    u8 *plain;
    size_t plen;
    int r = tls_open(x->tls, base, len, &used, &plain, &plen);
    if (r == TLS_NEED_MORE) {
        dt->BufferType = SECBUFFER_MISSING;
        dt->cbBuffer = 0;
        return SEC_E_INCOMPLETE_MESSAGE;
    }
    if (r < 0) {
        sec_log("[schannel] DecryptMessage: %s", tls_error_name(r));
        return r == TLS_E_BAD_MAC ? SEC_E_DECRYPT_FAILURE : r == TLS_E_PEER_ALERT ? SEC_E_ILLEGAL_MESSAGE : SEC_E_ILLEGAL_MESSAGE;
    }
    /* buffers: header, data, trailer, extra (Schannel's order) */
    SECBUFFER *b = msg->pBuffers;
    size_t hs = plain ? (size_t)(plain - base) : 5;
    if (!plain) plen = 0;
    b[0].BufferType = SECBUFFER_STREAM_HEADER; b[0].pvBuffer = base; b[0].cbBuffer = (u32)hs;
    b[1].BufferType = SECBUFFER_DATA; b[1].pvBuffer = base + hs; b[1].cbBuffer = (u32)plen;
    b[2].BufferType = SECBUFFER_STREAM_TRAILER; b[2].pvBuffer = base + hs + plen; b[2].cbBuffer = (u32)(used - hs - plen);
    if (used < len) { b[3].BufferType = SECBUFFER_EXTRA; b[3].pvBuffer = base + used; b[3].cbBuffer = (u32)(len - used); }
    else { b[3].BufferType = SECBUFFER_EMPTY; b[3].pvBuffer = NULL; b[3].cbBuffer = 0; }
    if (r == TLS_CLOSED) { b[1].cbBuffer = 0; return SEC_I_CONTEXT_EXPIRED; }
    return SEC_E_OK;
}

/* ---- packages and the function tables ------------------------------------------------------------- */
static SECURITY_STATUS pkg_info(const char *name, void **out, int wide)
{
    if (!out) return SEC_E_INVALID_PARAMETER;
    if (!name || !is_schannel(name)) return SEC_E_SECPKG_NOT_FOUND;
    *out = package_info(wide);
    return *out ? SEC_E_OK : SEC_E_INSUFFICIENT_MEMORY;
}
static SECURITY_STATUS WINAPI QuerySecurityPackageInfoW(const wchar *name, void **out)
{
    char *n = w_to_utf8(name, (size_t)-1);
    SECURITY_STATUS r = pkg_info(n, out, 1);
    proc_free(n);
    return r;
}
static SECURITY_STATUS WINAPI QuerySecurityPackageInfoA(const char *name, void **out) { return pkg_info(name, out, 0); }
static SECURITY_STATUS WINAPI EnumerateSecurityPackagesW(u32 *n, void **out) { if (n) *n = 1; if (out) *out = package_info(1); return SEC_E_OK; }
static SECURITY_STATUS WINAPI EnumerateSecurityPackagesA(u32 *n, void **out) { if (n) *n = 1; if (out) *out = package_info(0); return SEC_E_OK; }
static SECURITY_STATUS WINAPI CompleteAuthToken(SECHANDLE *h, SECBUFFERDESC *t) { (void)h; (void)t; return SEC_E_OK; }
static SECURITY_STATUS WINAPI NotSupported(void) { return SEC_E_UNSUPPORTED_FUNCTION; }

typedef struct {
    u32 dwVersion;
    void *EnumerateSecurityPackages, *QueryCredentialsAttributes, *AcquireCredentialsHandle, *FreeCredentialsHandle, *Reserved2,
         *InitializeSecurityContext, *AcceptSecurityContext, *CompleteAuthToken, *DeleteSecurityContext, *ApplyControlToken,
         *QueryContextAttributes, *ImpersonateSecurityContext, *RevertSecurityContext, *MakeSignature, *VerifySignature,
         *FreeContextBuffer, *QuerySecurityPackageInfo, *Reserved3, *Reserved4, *ExportSecurityContext, *ImportSecurityContext,
         *AddCredentials, *Reserved8, *QuerySecurityContextToken, *EncryptMessage, *DecryptMessage, *SetContextAttributes;
} SECFUNC_TABLE;
static const SECFUNC_TABLE table_w = { 1, (void *)EnumerateSecurityPackagesW, (void *)QueryCredentialsAttributesW, (void *)AcquireCredentialsHandleW,
    (void *)FreeCredentialsHandle, NULL, (void *)InitializeSecurityContextW, (void *)AcceptSecurityContext, (void *)CompleteAuthToken,
    (void *)DeleteSecurityContext, (void *)ApplyControlToken, (void *)QueryContextAttributesW, (void *)NotSupported, (void *)NotSupported,
    (void *)NotSupported, (void *)NotSupported, (void *)FreeContextBuffer, (void *)QuerySecurityPackageInfoW, NULL, NULL,
    (void *)NotSupported, (void *)NotSupported, (void *)NotSupported, NULL, (void *)NotSupported, (void *)EncryptMessage,
    (void *)DecryptMessage, (void *)SetContextAttributesW };
static const SECFUNC_TABLE table_a = { 1, (void *)EnumerateSecurityPackagesA, (void *)QueryCredentialsAttributesW, (void *)AcquireCredentialsHandleA,
    (void *)FreeCredentialsHandle, NULL, (void *)InitializeSecurityContextA, (void *)AcceptSecurityContext, (void *)CompleteAuthToken,
    (void *)DeleteSecurityContext, (void *)ApplyControlToken, (void *)QueryContextAttributesA, (void *)NotSupported, (void *)NotSupported,
    (void *)NotSupported, (void *)NotSupported, (void *)FreeContextBuffer, (void *)QuerySecurityPackageInfoA, NULL, NULL,
    (void *)NotSupported, (void *)NotSupported, (void *)NotSupported, NULL, (void *)NotSupported, (void *)EncryptMessage,
    (void *)DecryptMessage, (void *)SetContextAttributesW };
static const void *WINAPI InitSecurityInterfaceW(void) { return &table_w; }
static const void *WINAPI InitSecurityInterfaceA(void) { return &table_a; }

#define E(n) { #n, (void *)n }
static const export_t secur32_exports[] = {
    E(AcquireCredentialsHandleW), E(AcquireCredentialsHandleA), E(FreeCredentialsHandle), E(FreeContextBuffer),
    E(InitializeSecurityContextW), E(InitializeSecurityContextA), E(AcceptSecurityContext), E(DeleteSecurityContext),
    E(ApplyControlToken), E(QueryContextAttributesW), E(QueryContextAttributesA), E(QueryCredentialsAttributesW),
    E(SetContextAttributesW), E(EncryptMessage), E(DecryptMessage), E(QuerySecurityPackageInfoW), E(QuerySecurityPackageInfoA),
    E(EnumerateSecurityPackagesW), E(EnumerateSecurityPackagesA), E(CompleteAuthToken), E(InitSecurityInterfaceW),
    E(InitSecurityInterfaceA),
    { "SealMessage", (void *)EncryptMessage }, { "UnsealMessage", (void *)DecryptMessage },
    { NULL, NULL }
};
USER_DLL(secur32, "secur32.dll", secur32_exports);
USER_DLL(sspicli, "sspicli.dll", secur32_exports);
USER_DLL(schannel, "schannel.dll", secur32_exports);
