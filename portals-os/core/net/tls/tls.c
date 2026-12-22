/*
 * tls.c - the TLS 1.2 / 1.3 engine (see tls.h). Organisation:
 *   suites and groups; byte writers/readers; the record layer (AEAD
 *   protection, in place); the transcript; key schedules (TLS 1.3 HKDF,
 *   TLS 1.2 PRF + extended master secret); key exchange; signatures;
 *   the client and server handshake state machines; tls_feed / tls_open.
 */
#include "tls.h"

/* ---- cipher suites, groups, signature schemes ----------------------------------------- */
typedef struct { u16 id; const char *name; u16 ver; u8 aead, keylen; u8 hash; u8 kx; } suite_t;
enum { AEAD_GCM = 1, AEAD_CHACHA = 2 };
static const suite_t suites[] = {
    { 0x1301, "TLS_AES_128_GCM_SHA256", TLS_V13, AEAD_GCM, 16, HASH_SHA256, 0 },
    { 0x1302, "TLS_AES_256_GCM_SHA384", TLS_V13, AEAD_GCM, 32, HASH_SHA384, 0 },
    { 0x1303, "TLS_CHACHA20_POLY1305_SHA256", TLS_V13, AEAD_CHACHA, 32, HASH_SHA256, 0 },
    { 0xC02B, "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256", TLS_V12, AEAD_GCM, 16, HASH_SHA256, KEY_EC },
    { 0xC02C, "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384", TLS_V12, AEAD_GCM, 32, HASH_SHA384, KEY_EC },
    { 0xCCA9, "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256", TLS_V12, AEAD_CHACHA, 32, HASH_SHA256, KEY_EC },
    { 0xC02F, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256", TLS_V12, AEAD_GCM, 16, HASH_SHA256, KEY_RSA },
    { 0xC030, "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384", TLS_V12, AEAD_GCM, 32, HASH_SHA384, KEY_RSA },
    { 0xCCA8, "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256", TLS_V12, AEAD_CHACHA, 32, HASH_SHA256, KEY_RSA },
};
#define NSUITES ((int)(sizeof suites / sizeof suites[0]))
#define G_X25519 0x001d
#define G_P256   0x0017
#define G_P384   0x0018
static const u16 groups[] = { G_X25519, G_P256, G_P384 };
static const u16 sigschemes[] = { 0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601 };
static const u8 HRR_RANDOM[32] = { 0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11, 0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
                                   0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E, 0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C };
static const u8 DOWNGRADE12[8] = { 0x44, 0x4F, 0x57, 0x4E, 0x47, 0x52, 0x44, 0x01 };

enum { HT_CLIENT_HELLO = 1, HT_SERVER_HELLO = 2, HT_NEW_SESSION_TICKET = 4, HT_END_OF_EARLY_DATA = 5,
       HT_ENCRYPTED_EXTENSIONS = 8, HT_CERTIFICATE = 11, HT_SERVER_KEY_EXCHANGE = 12, HT_CERTIFICATE_REQUEST = 13,
       HT_SERVER_HELLO_DONE = 14, HT_CERTIFICATE_VERIFY = 15, HT_CLIENT_KEY_EXCHANGE = 16, HT_FINISHED = 20,
       HT_KEY_UPDATE = 24, HT_MESSAGE_HASH = 254 };
enum { CT_CCS = 20, CT_ALERT = 21, CT_HANDSHAKE = 22, CT_APP = 23 };
enum { A_CLOSE_NOTIFY = 0, A_UNEXPECTED = 10, A_BAD_MAC = 20, A_OVERFLOW = 22, A_HANDSHAKE_FAILURE = 40, A_BAD_CERT = 42,
       A_CERT_EXPIRED = 45, A_CERT_UNKNOWN = 46, A_ILLEGAL = 47, A_UNKNOWN_CA = 48, A_DECODE = 50, A_DECRYPT = 51,
       A_PROTOCOL_VERSION = 70, A_INTERNAL = 80, A_MISSING_EXT = 109, A_UNSUPPORTED_EXT = 110, A_NO_ALPN = 120 };

enum { ST_START, ST_C_WAIT_SH, ST_C13_WAIT_EE, ST_C13_WAIT_CERT_CR, ST_C13_WAIT_CERT, ST_C13_WAIT_CV, ST_C13_WAIT_FIN,
       ST_C12_WAIT_CERT, ST_C12_WAIT_SKE, ST_C12_WAIT_SHD, ST_C12_WAIT_CCS, ST_C12_WAIT_FIN,
       ST_S_WAIT_CH, ST_S13_WAIT_FIN, ST_S12_WAIT_CKE, ST_S12_WAIT_CCS, ST_S12_WAIT_FIN,
       ST_DONE, ST_ERROR };

/* ---- byte writer / reader ------------------------------------------------------------------- */
typedef struct { u8 *p; size_t n, cap; int err; } wbuf;
static void w_need(wbuf *b, size_t k)
{
    if (b->n + k <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 1024;
    while (nc < b->n + k) nc *= 2;
    u8 *np = tls_realloc(b->p, nc);
    if (!np) { b->err = 1; return; }
    b->p = np; b->cap = nc;
}
static void w_bytes(wbuf *b, const void *d, size_t k) { w_need(b, k); if (b->err) return; if (k) memcpy(b->p + b->n, d, k); b->n += k; }
static void w_u8(wbuf *b, u32 v) { u8 x = (u8)v; w_bytes(b, &x, 1); }
static void w_u16(wbuf *b, u32 v) { u8 x[2] = { (u8)(v >> 8), (u8)v }; w_bytes(b, x, 2); }
static void w_u24(wbuf *b, u32 v) { u8 x[3] = { (u8)(v >> 16), (u8)(v >> 8), (u8)v }; w_bytes(b, x, 3); }
static size_t w_open(wbuf *b, int lb) { size_t m = b->n; u8 z[3] = { 0 }; w_bytes(b, z, (size_t)lb); return m; }
static void w_close(wbuf *b, size_t m, int lb)
{
    if (b->err) return;
    size_t len = b->n - m - (size_t)lb;
    for (int i = 0; i < lb; i++) b->p[m + i] = (u8)(len >> (8 * (lb - 1 - i)));
}
static void w_free(wbuf *b) { tls_free(b->p); memset(b, 0, sizeof *b); }

typedef struct { const u8 *p; size_t n; int err; } rbuf;
static u32 r_n(rbuf *r, int k)
{
    if (r->n < (size_t)k) { r->err = 1; r->n = 0; return 0; }
    u32 v = 0;
    for (int i = 0; i < k; i++) v = (v << 8) | r->p[i];
    r->p += k; r->n -= (size_t)k;
    return v;
}
static const u8 *r_bytes(rbuf *r, size_t k)
{
    if (r->n < k) { r->err = 1; r->n = 0; return NULL; }
    const u8 *p = r->p;
    r->p += k; r->n -= k;
    return p;
}
static rbuf r_vec(rbuf *r, int lb)               /* a length-prefixed vector */
{
    rbuf s = { NULL, 0, 0 };
    size_t len = r_n(r, lb);
    const u8 *p = r_bytes(r, len);
    if (!p) { s.err = 1; return s; }
    s.p = p; s.n = len;
    return s;
}

/* ---- the connection ---------------------------------------------------------------------------- */
typedef struct { int on; u8 aead; u8 key[32]; u8 iv[12]; u64 seq; gcm_key gk; u8 secret[HASH_MAX]; } dirkey;

struct tls_conn {
    const tls_config *cfg;
    int server, state, error;
    u16 version, offered_max;
    const suite_t *si;
    const hash_desc *H;
    u8 crandom[32], srandom[32];
    u8 sid[32]; int sidlen;
    /* key exchange: our share(s) */
    u16 group;
    u8 x_priv[32], x_pub[32];
    u8 e_priv[EC_MAX_BYTES], e_pub[1 + 2 * EC_MAX_BYTES]; int e_curve;
    u8 shared[EC_MAX_BYTES]; int shared_len;
    /* transcript */
    hash_ctx th256, th384;
    /* secrets */
    u8 hs_secret[HASH_MAX], master[HASH_MAX], c_hs[HASH_MAX], s_hs[HASH_MAX], exporter[HASH_MAX];
    dirkey rd, wr;
    /* handshake reassembly */
    u8 *hs; size_t hs_len, hs_cap;
    /* output */
    wbuf out; size_t out_off;
    /* peer */
    x509 *peer[X509_MAX_CHAIN]; int npeer;
    x509_chain chain; int chain_checked;
    u16 peer_sigscheme;
    /* negotiated details */
    char alpn[32], sni[256];
    int ems, hrr, cert_requested, ccs_seen, sent_ccs, first_record, renego_info;
    u16 cookie_len; u8 *cookie;
    u16 hrr_group;
    int alert_sent, alert_recv, last_alert, closed;
    /* server */
    u16 c_groups[16]; int nc_groups;
    u16 c_sigs[32]; int nc_sigs;
    int c_v13, c_v12, c_ems, c_renego;
    u8 c_share[1 + 2 * EC_MAX_BYTES]; int c_share_len; u16 c_share_group;
    u16 sig_choice;
    char c_alpn_pick[32];
    u8 ch1_seen;
};

const char *tls_error_name(int e)
{
    switch (e) {
    case TLS_OK: return "ok"; case TLS_DONE: return "done"; case TLS_DATA: return "data"; case TLS_AGAIN: return "again";
    case TLS_NEED_MORE: return "need more"; case TLS_CLOSED: return "closed";
    case TLS_E_INTERNAL: return "internal error"; case TLS_E_DECODE: return "malformed message";
    case TLS_E_UNEXPECTED: return "unexpected message"; case TLS_E_HANDSHAKE: return "no common parameters";
    case TLS_E_BAD_MAC: return "record authentication failed"; case TLS_E_CERT: return "certificate not accepted";
    case TLS_E_PEER_ALERT: return "the peer sent an alert"; case TLS_E_SIGNATURE: return "bad handshake signature";
    case TLS_E_VERSION: return "no common protocol version"; case TLS_E_NOMEM: return "out of memory";
    case TLS_E_STATE: return "wrong state"; case TLS_E_ALPN: return "no common application protocol";
    }
    return "?";
}

static int suite_enabled(const tls_conn *c, int i) { return !(c->cfg->suites_off & (1u << i)); }
static int group_enabled(const tls_conn *c, u16 g)
{
    int bit = g == G_X25519 ? 0 : g == G_P256 ? 1 : g == G_P384 ? 2 : -1;
    return bit >= 0 && !(c->cfg->groups_off & (1 << bit));
}
static const suite_t *suite_by_id(u16 id) { for (int i = 0; i < NSUITES; i++) if (suites[i].id == id) return &suites[i]; return NULL; }
static int suite_index(const suite_t *s) { return (int)(s - suites); }
static u16 vmin(const tls_conn *c) { return c->cfg->min_version ? c->cfg->min_version : TLS_V12; }
static u16 vmax(const tls_conn *c) { return c->cfg->max_version ? c->cfg->max_version : TLS_V13; }

/* order of preference: AES-GCM first with AES-NI, else ChaCha20 (our portable AES is slow) */
static void suite_order(int out[NSUITES])
{
    static const int with_ni[NSUITES] = { 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    static const int without[NSUITES] = { 2, 0, 1, 5, 3, 4, 8, 6, 7 };
    memcpy(out, tls_have_aesni() ? with_ni : without, sizeof with_ni);
}

/* ---- output and records ------------------------------------------------------------------------- */
static void nonce_for(const dirkey *d, int tls13, u8 nonce[12])
{
    memcpy(nonce, d->iv, 12);
    if (tls13 || d->aead == AEAD_CHACHA) for (int i = 0; i < 8; i++) nonce[4 + i] ^= (u8)(d->seq >> (56 - 8 * i));
    else st64be(nonce + 4, d->seq);              /* TLS 1.2 GCM: salt || explicit nonce (= sequence number) */
}

static void aead_seal(const dirkey *d, const u8 nonce[12], const u8 *aad, size_t alen, u8 *buf, size_t len, u8 *tag)
{
    if (d->aead == AEAD_GCM) gcm_seal(&d->gk, nonce, 12, aad, alen, buf, len, buf, tag, 16);
    else chacha20poly1305_seal(d->key, nonce, aad, alen, buf, len, buf, tag);
}
static int aead_open(const dirkey *d, const u8 nonce[12], const u8 *aad, size_t alen, u8 *buf, size_t len, const u8 *tag)
{
    if (d->aead == AEAD_GCM) return gcm_open(&d->gk, nonce, 12, aad, alen, buf, len, buf, tag, 16);
    return chacha20poly1305_open(d->key, nonce, aad, alen, buf, len, buf, tag);
}

size_t tls_header_size(const tls_conn *c)
{
    return c->version == TLS_V12 && c->wr.aead == AEAD_GCM ? 13 : 5;
}
size_t tls_trailer_size(const tls_conn *c) { return c->version == TLS_V13 ? 17 : 16; }

/* protect one record: hdr (header size), data in place, trailer (tag [+ type]) */
static void seal_inplace(tls_conn *c, u8 type, u8 *hdr, u8 *data, size_t len, u8 *trailer, size_t *tlen)
{
    dirkey *d = &c->wr;
    u8 nonce[12];
    nonce_for(d, c->version == TLS_V13, nonce);
    if (c->version == TLS_V13) {
        /* inner plaintext = data || type: the type byte lives in the trailer, so encrypt data and it in two steps */
        size_t total = len + 1 + 16;
        hdr[0] = CT_APP; hdr[1] = 3; hdr[2] = 3; hdr[3] = (u8)(total >> 8); hdr[4] = (u8)total;
        if (d->aead == AEAD_GCM) {
            gcm_stream s; u8 tag[16];
            trailer[0] = type;
            gcm_start(&s, &d->gk, nonce, 12);
            gcm_aad(&s, hdr, 5);
            gcm_crypt(&s, data, data, len, 1);
            gcm_crypt(&s, trailer, trailer, 1, 1);
            gcm_tag(&s, tag);
            memcpy(trailer + 1, tag, 16);
        } else {
            /* ChaCha20 keystream is positional: encrypt data and the type byte as one virtual stream */
            u8 *tmp = tls_alloc(len + 1);
            if (!tmp) { *tlen = 0; return; }
            memcpy(tmp, data, len); tmp[len] = type;
            chacha20poly1305_seal(d->key, nonce, hdr, 5, tmp, len + 1, tmp, trailer + 1);
            memcpy(data, tmp, len); trailer[0] = tmp[len];
            tls_free(tmp);
        }
        *tlen = 17;
    } else {
        u8 aad[13];
        st64be(aad, d->seq); aad[8] = type; aad[9] = 3; aad[10] = 3; aad[11] = (u8)(len >> 8); aad[12] = (u8)len;
        size_t total = len + 16 + (d->aead == AEAD_GCM ? 8 : 0);
        hdr[0] = type; hdr[1] = 3; hdr[2] = 3; hdr[3] = (u8)(total >> 8); hdr[4] = (u8)total;
        if (d->aead == AEAD_GCM) st64be(hdr + 5, d->seq);
        aead_seal(d, nonce, aad, 13, data, len, trailer);
        *tlen = 16;
    }
    d->seq++;
}

/* append records of this type with the current write protection */
static int send_record(tls_conn *c, u8 type, const u8 *data, size_t len)
{
    do {
        size_t n = len > TLS_MAX_PLAIN ? TLS_MAX_PLAIN : len;
        if (!c->wr.on) {
            u8 h[5] = { type, 3, c->first_record ? 1 : 3, (u8)(n >> 8), (u8)n };
            c->first_record = 0;
            w_bytes(&c->out, h, 5);
            w_bytes(&c->out, data, n);
        } else {
            size_t hs = tls_header_size(c), ts = tls_trailer_size(c);
            w_need(&c->out, hs + n + ts);
            if (c->out.err) return TLS_E_NOMEM;
            u8 *base = c->out.p + c->out.n;
            memcpy(base + hs, data, n);
            size_t tl;
            seal_inplace(c, type, base, base + hs, n, base + hs + n, &tl);
            c->out.n += hs + n + tl;
        }
        data += n; len -= n;
    } while (len);
    return c->out.err ? TLS_E_NOMEM : 0;
}

static void send_alert(tls_conn *c, int level, int desc)
{
    if (c->alert_sent) return;
    u8 a[2] = { (u8)level, (u8)desc };
    send_record(c, CT_ALERT, a, 2);
    c->alert_sent = 1;
    c->last_alert = desc;
}

static int fail(tls_conn *c, int alert, int err)
{
    if (c->state != ST_ERROR) {
        if (alert >= 0) send_alert(c, 2, alert);
        c->state = ST_ERROR;
        c->error = err;
    }
    return c->error;
}

const u8 *tls_output(tls_conn *c, size_t *len) { *len = c->out.n - c->out_off; return c->out.p ? c->out.p + c->out_off : NULL; }
void tls_output_done(tls_conn *c, size_t n)
{
    c->out_off += n;
    if (c->out_off >= c->out.n) { c->out.n = 0; c->out_off = 0; }
}

/* ---- transcript ----------------------------------------------------------------------------------- */
static void th_add(tls_conn *c, const u8 *m, size_t len) { hash_update(&c->th256, m, len); hash_update(&c->th384, m, len); }
static void th_get(tls_conn *c, u8 *out) { hash_peek(c->H->id == HASH_SHA384 ? &c->th384 : &c->th256, out); }

/* a handshake message: header + body into the transcript and out as records */
static int send_hs(tls_conn *c, wbuf *m)        /* m->p[0..4) reserved for the header */
{
    if (m->err) { w_free(m); return fail(c, A_INTERNAL, TLS_E_NOMEM); }
    size_t len = m->n - 4;
    m->p[1] = (u8)(len >> 16); m->p[2] = (u8)(len >> 8); m->p[3] = (u8)len;
    th_add(c, m->p, m->n);
    int r = send_record(c, CT_HANDSHAKE, m->p, m->n);
    w_free(m);
    return r;
}
static void hs_begin(wbuf *m, u8 type) { memset(m, 0, sizeof *m); w_u8(m, type); w_u24(m, 0); }

/* ---- key schedules ---------------------------------------------------------------------------------- */
static void set_keys(tls_conn *c, dirkey *d, const u8 *key, const u8 *iv, int ivlen)
{
    d->aead = c->si->aead;
    memcpy(d->key, key, c->si->keylen);
    memset(d->iv, 0, 12);
    memcpy(d->iv, iv, (size_t)ivlen);
    if (d->aead == AEAD_GCM) gcm_setkey(&d->gk, d->key, c->si->keylen);
    d->seq = 0;
    d->on = 1;
}

static void set_traffic13(tls_conn *c, dirkey *d, const u8 *secret)
{
    u8 key[32], iv[12];
    hkdf_expand_label(c->H, secret, "key", NULL, 0, key, c->si->keylen);
    hkdf_expand_label(c->H, secret, "iv", NULL, 0, iv, 12);
    memcpy(d->secret, secret, c->H->size);
    set_keys(c, d, key, iv, 12);
    tls_wipe(key, sizeof key);
}

static void derive13(tls_conn *c, const u8 *secret, const char *label, const u8 *thash, u8 *out)
{
    hkdf_expand_label(c->H, secret, label, thash, c->H->size, out, c->H->size);
}

/* after ServerHello: handshake secret, client/server handshake traffic secrets, master secret */
static void schedule13_handshake(tls_conn *c)
{
    const hash_desc *H = c->H;
    size_t hl = H->size;
    u8 zeros[HASH_MAX] = { 0 }, early[HASH_MAX], derived[HASH_MAX], empty[HASH_MAX], th[HASH_MAX];
    hkdf_extract(H, NULL, 0, zeros, hl, early);
    hash_once(H, "", 0, empty);
    derive13(c, early, "derived", empty, derived);
    hkdf_extract(H, derived, hl, c->shared, (size_t)c->shared_len, c->hs_secret);
    th_get(c, th);
    derive13(c, c->hs_secret, "c hs traffic", th, c->c_hs);
    derive13(c, c->hs_secret, "s hs traffic", th, c->s_hs);
    derive13(c, c->hs_secret, "derived", empty, derived);
    hkdf_extract(H, derived, hl, zeros, hl, c->master);
    tls_wipe(c->shared, sizeof c->shared);
}

static void finished13(tls_conn *c, const u8 *base, u8 *out)    /* HMAC(finished_key, transcript) */
{
    u8 fk[HASH_MAX], th[HASH_MAX];
    hkdf_expand_label(c->H, base, "finished", NULL, 0, fk, c->H->size);
    th_get(c, th);
    hmac(c->H, fk, c->H->size, th, c->H->size, out);
    tls_wipe(fk, sizeof fk);
}

/* after the server Finished is in the transcript: application traffic secrets */
static void schedule13_app(tls_conn *c, u8 *c_ap, u8 *s_ap)
{
    u8 th[HASH_MAX];
    th_get(c, th);
    derive13(c, c->master, "c ap traffic", th, c_ap);
    derive13(c, c->master, "s ap traffic", th, s_ap);
    derive13(c, c->master, "exp master", th, c->exporter);
}

static void keys12(tls_conn *c)
{
    u8 seed[64], kb[2 * 32 + 2 * 12];
    int kl = c->si->keylen, ivl = c->si->aead == AEAD_GCM ? 4 : 12;
    if (c->ems) {
        u8 sh[HASH_MAX];
        th_get(c, sh);
        tls12_prf(c->H, c->shared, (size_t)c->shared_len, "extended master secret", sh, c->H->size, c->master, 48);
    } else {
        memcpy(seed, c->crandom, 32); memcpy(seed + 32, c->srandom, 32);
        tls12_prf(c->H, c->shared, (size_t)c->shared_len, "master secret", seed, 64, c->master, 48);
    }
    tls_wipe(c->shared, sizeof c->shared);
    memcpy(seed, c->srandom, 32); memcpy(seed + 32, c->crandom, 32);
    tls12_prf(c->H, c->master, 48, "key expansion", seed, 64, kb, (size_t)(2 * kl + 2 * ivl));
    /* client key, server key, client IV, server IV; armed later (ChangeCipherSpec) */
    dirkey *cw = c->server ? &c->rd : &c->wr, *sw = c->server ? &c->wr : &c->rd;
    set_keys(c, cw, kb, kb + 2 * kl, ivl);
    set_keys(c, sw, kb + kl, kb + 2 * kl + ivl, ivl);
    cw->on = 0; sw->on = 0;
    tls_wipe(kb, sizeof kb);
}

static void finished12(tls_conn *c, int from_client, u8 out[12])
{
    u8 th[HASH_MAX];
    th_get(c, th);
    tls12_prf(c->H, c->master, 48, from_client ? "client finished" : "server finished", th, c->H->size, out, 12);
}

/* ---- key exchange ------------------------------------------------------------------------------------ */
static int share_make(tls_conn *c, u16 g, u8 *out, int *len)
{
    if (g == G_X25519) {
        tls_random(c->x_priv, 32);
        x25519_base(c->x_pub, c->x_priv);
        memcpy(out, c->x_pub, 32);
        *len = 32;
        return 0;
    }
    int curve = g == G_P256 ? EC_P256 : g == G_P384 ? EC_P384 : 0;
    if (!curve || ec_keygen(curve, c->e_priv, c->e_pub)) return -1;
    c->e_curve = curve;
    *len = 1 + 2 * ec_size(curve);
    memcpy(out, c->e_pub, (size_t)*len);
    return 0;
}

static int share_finish(tls_conn *c, u16 g, const u8 *peer, size_t plen)
{
    if (g == G_X25519) {
        if (plen != 32 || x25519_shared(c->shared, c->x_priv, peer)) return -1;
        c->shared_len = 32;
        tls_wipe(c->x_priv, 32);
        return 0;
    }
    int curve = g == G_P256 ? EC_P256 : g == G_P384 ? EC_P384 : 0;
    if (!curve || curve != c->e_curve || ec_ecdh(curve, c->e_priv, peer, plen, c->shared)) return -1;
    c->shared_len = ec_size(curve);
    tls_wipe(c->e_priv, sizeof c->e_priv);
    return 0;
}

/* ---- signatures ---------------------------------------------------------------------------------------- */
static int scheme_info(u16 s, int *alg, int *hash, int *curve)
{
    *curve = 0;
    switch (s) {
    case 0x0401: *alg = SIGALG_RSA_PKCS1; *hash = HASH_SHA256; return 0;
    case 0x0501: *alg = SIGALG_RSA_PKCS1; *hash = HASH_SHA384; return 0;
    case 0x0601: *alg = SIGALG_RSA_PKCS1; *hash = HASH_SHA512; return 0;
    case 0x0804: *alg = SIGALG_RSA_PSS; *hash = HASH_SHA256; return 0;
    case 0x0805: *alg = SIGALG_RSA_PSS; *hash = HASH_SHA384; return 0;
    case 0x0806: *alg = SIGALG_RSA_PSS; *hash = HASH_SHA512; return 0;
    case 0x0403: *alg = SIGALG_ECDSA; *hash = HASH_SHA256; *curve = EC_P256; return 0;
    case 0x0503: *alg = SIGALG_ECDSA; *hash = HASH_SHA384; *curve = EC_P384; return 0;
    }
    return -1;
}

/* the peer's signature over data with scheme s by the key of its certificate */
static int verify_sig(tls_conn *c, u16 s, const u8 *data, size_t len, const u8 *sig, size_t slen)
{
    int alg, hash, curve, found = 0;
    for (size_t i = 0; i < sizeof sigschemes / sizeof sigschemes[0]; i++) if (sigschemes[i] == s) found = 1;
    if (!found || scheme_info(s, &alg, &hash, &curve) || !c->npeer) return -1;
    const x509 *leaf = c->peer[0];
    if (c->version == TLS_V13 && (alg == SIGALG_RSA_PKCS1 || (curve && curve != leaf->curve))) return -1;
    if ((alg == SIGALG_ECDSA) != (leaf->key_type == KEY_EC)) return -1;
    c->peer_sigscheme = s;
    return x509_verify_data(leaf, alg, hash, -1, data, len, sig, slen);
}

static int sign_data(tls_conn *c, u16 s, const u8 *data, size_t len, u8 *sig, size_t *slen)
{
    int alg, hash, curve;
    const tls_privkey *k = c->cfg->key;
    u8 d[HASH_MAX];
    if (!k || scheme_info(s, &alg, &hash, &curve)) return -1;
    hash_once(hash_get(hash), data, len, d);
    if (alg == SIGALG_ECDSA) {
        u8 r[EC_MAX_BYTES], ss[EC_MAX_BYTES];
        if (k->type != KEY_EC || ecdsa_sign(k->curve, k->ec_priv, d, hash_get(hash)->size, hash, r, ss)) return -1;
        *slen = (size_t)ecdsa_sig_to_der(r, ss, ec_size(k->curve), sig);
        return 0;
    }
    if (k->type != KEY_RSA) return -1;
    *slen = (size_t)k->rsa->bytes;
    return alg == SIGALG_RSA_PSS ? rsa_pss_sign(k->rsa, hash, d, sig) : rsa_pkcs1_sign(k->rsa, hash, d, sig);
}

/* ---- certificates ----------------------------------------------------------------------------------------- */
static void drop_peer(tls_conn *c) { for (int i = 0; i < c->npeer; i++) x509_delete(c->peer[i]); c->npeer = 0; }

static int parse_certificate(tls_conn *c, rbuf *r)
{
    if (c->version == TLS_V13) { rbuf ctx = r_vec(r, 1); if (ctx.err || ctx.n) return -1; }
    rbuf list = r_vec(r, 3);
    if (list.err || r->n) return -1;
    drop_peer(c);
    while (list.n) {
        rbuf cert = r_vec(&list, 3);
        if (c->version == TLS_V13) { rbuf ext = r_vec(&list, 2); (void)ext; }
        if (cert.err || list.err) return -1;
        if (c->npeer < X509_MAX_CHAIN) {
            x509 *x = x509_new(cert.p, cert.n);
            if (!x) { if (c->npeer == 0) return -2; continue; }   /* an unparsable extra certificate is skipped */
            c->peer[c->npeer++] = x;
        }
    }
    return 0;
}

static int check_chain(tls_conn *c)
{
    if (!c->npeer) return fail(c, c->version == TLS_V13 ? A_DECODE : A_HANDSHAKE_FAILURE, TLS_E_CERT);
    const x509 *leaf = c->peer[0];
    if (leaf->key_type == KEY_NONE || (leaf->key_type == KEY_EC && !leaf->curve)) return fail(c, A_UNKNOWN_CA, TLS_E_CERT);
    if (c->cfg->verify == TLS_VERIFY_NONE) return 0;
    x509_verify_chain(c->cfg->roots, c->peer, c->npeer, c->cfg->no_host_check ? NULL : c->cfg->server_name, tls_time(),
                      X509_PURPOSE_SERVER, &c->chain);
    c->chain_checked = 1;
    switch (c->chain.error) {
    case X509_OK: return 0;
    case X509_E_UNTRUSTED: case X509_E_PARTIAL: return fail(c, A_UNKNOWN_CA, TLS_E_CERT);
    case X509_E_EXPIRED: return fail(c, A_CERT_EXPIRED, TLS_E_CERT);
    case X509_E_HOSTNAME: return fail(c, A_CERT_UNKNOWN, TLS_E_CERT);
    default: return fail(c, A_BAD_CERT, TLS_E_CERT);
    }
}

static int send_certificate(tls_conn *c, int empty)
{
    wbuf m;
    hs_begin(&m, HT_CERTIFICATE);
    if (c->version == TLS_V13) w_u8(&m, 0);
    size_t l = w_open(&m, 3);
    for (int i = 0; !empty && i < c->cfg->ncerts; i++) {
        size_t cl = w_open(&m, 3);
        w_bytes(&m, c->cfg->certs[i]->der, c->cfg->certs[i]->len);
        w_close(&m, cl, 3);
        if (c->version == TLS_V13) w_u16(&m, 0);
    }
    w_close(&m, l, 3);
    return send_hs(c, &m);
}

/* ---- ClientHello ------------------------------------------------------------------------------------------- */
static int is_ip_literal(const char *h)
{
    int digits_dots = 1;
    for (const char *p = h; *p; p++) {
        if (*p == ':') return 1;
        if (!((*p >= '0' && *p <= '9') || *p == '.')) digits_dots = 0;
    }
    return digits_dots;
}

static void put_alpn(wbuf *m, const char *list)
{
    size_t l = w_open(m, 2);
    for (const char *p = list; *p; ) {
        const char *e = p;
        while (*e && *e != ',') e++;
        if (e > p && e - p < 256) { w_u8(m, (u32)(e - p)); w_bytes(m, p, (size_t)(e - p)); }
        p = *e ? e + 1 : e;
    }
    w_close(m, l, 2);
}

static int send_client_hello(tls_conn *c)
{
    wbuf m;
    int order[NSUITES];
    suite_order(order);
    hs_begin(&m, HT_CLIENT_HELLO);
    w_u16(&m, TLS_V12);
    w_bytes(&m, c->crandom, 32);
    w_u8(&m, (u32)c->sidlen); w_bytes(&m, c->sid, (size_t)c->sidlen);
    size_t l = w_open(&m, 2);
    for (int k = 0; k < NSUITES; k++) {
        const suite_t *s = &suites[order[k]];
        if (suite_enabled(c, order[k]) && s->ver >= vmin(c) && s->ver <= vmax(c))
            w_u16(&m, s->id);
    }
    if (vmax(c) >= TLS_V12) w_u16(&m, 0x00FF);  /* TLS_EMPTY_RENEGOTIATION_INFO_SCSV */
    w_close(&m, l, 2);
    w_u8(&m, 1); w_u8(&m, 0);                    /* compression: null */
    size_t exts = w_open(&m, 2);
    const char *host = c->cfg->server_name;
    if (host && *host && !is_ip_literal(host)) {   /* server_name */
        size_t hl = strlen(host);
        w_u16(&m, 0); w_u16(&m, (u32)(hl + 5)); w_u16(&m, (u32)(hl + 3)); w_u8(&m, 0); w_u16(&m, (u32)hl); w_bytes(&m, host, hl);
    }
    w_u16(&m, 10);                               /* supported_groups */
    size_t g = w_open(&m, 2), gl = w_open(&m, 2);
    for (size_t i = 0; i < sizeof groups / sizeof groups[0]; i++) if (group_enabled(c, groups[i])) w_u16(&m, groups[i]);
    w_close(&m, gl, 2); w_close(&m, g, 2);
    w_u16(&m, 11); w_u16(&m, 2); w_u8(&m, 1); w_u8(&m, 0);   /* ec_point_formats: uncompressed */
    w_u16(&m, 13);                               /* signature_algorithms */
    size_t s = w_open(&m, 2), sl = w_open(&m, 2);
    for (size_t i = 0; i < sizeof sigschemes / sizeof sigschemes[0]; i++) w_u16(&m, sigschemes[i]);
    w_close(&m, sl, 2); w_close(&m, s, 2);
    if (c->cfg->alpn && *c->cfg->alpn) { w_u16(&m, 16); size_t a = w_open(&m, 2); put_alpn(&m, c->cfg->alpn); w_close(&m, a, 2); }
    if (vmin(c) <= TLS_V12) { w_u16(&m, 23); w_u16(&m, 0); }   /* extended_master_secret */
    if (vmax(c) >= TLS_V13) {
        w_u16(&m, 43);                           /* supported_versions */
        size_t v = w_open(&m, 2), vl = w_open(&m, 1);
        w_u16(&m, TLS_V13);
        if (vmin(c) <= TLS_V12) w_u16(&m, TLS_V12);
        w_close(&m, vl, 1); w_close(&m, v, 2);
        if (c->cookie_len) { w_u16(&m, 44); w_u16(&m, c->cookie_len + 2u); w_u16(&m, c->cookie_len); w_bytes(&m, c->cookie, c->cookie_len); }
        w_u16(&m, 45); w_u16(&m, 2); w_u8(&m, 1); w_u8(&m, 1);   /* psk_key_exchange_modes: psk_dhe_ke (tickets are ignored) */
        w_u16(&m, 51);                           /* key_share: one share */
        size_t k = w_open(&m, 2), kl = w_open(&m, 2);
        u8 share[1 + 2 * EC_MAX_BYTES];
        int len;
        if (share_make(c, c->group, share, &len)) { w_free(&m); return fail(c, A_INTERNAL, TLS_E_INTERNAL); }
        w_u16(&m, c->group); w_u16(&m, (u32)len); w_bytes(&m, share, (size_t)len);
        w_close(&m, kl, 2); w_close(&m, k, 2);
    }
    w_close(&m, exts, 2);
    return send_hs(c, &m);
}

int tls_start(tls_conn *c)
{
    if (c->server || c->state != ST_START) return TLS_E_STATE;
    tls_random(c->crandom, 32);
    c->sidlen = 0;
    if (vmax(c) >= TLS_V13) { c->sidlen = 32; tls_random(c->sid, 32); }   /* middlebox compatibility */
    c->group = group_enabled(c, G_X25519) ? G_X25519 : group_enabled(c, G_P256) ? G_P256 : G_P384;
    c->first_record = 1;
    int r = send_client_hello(c);
    if (r < 0) return r;
    c->state = ST_C_WAIT_SH;
    return TLS_OK;
}

static int check_alpn(tls_conn *c, const char *p)
{
    const char *list = c->cfg->alpn;
    size_t pl = strlen(p);
    if (!list) return -1;
    for (const char *q = list; *q; ) {
        const char *e = q;
        while (*e && *e != ',') e++;
        if ((size_t)(e - q) == pl && !memcmp(q, p, pl)) return 0;
        q = *e ? e + 1 : e;
    }
    return -1;
}

/* ---- client: ServerHello / HelloRetryRequest -------------------------------------------------------------- */
static int client_server_hello(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 };
    u16 legacy = (u16)r_n(&r, 2);
    const u8 *random = r_bytes(&r, 32);
    rbuf sid = r_vec(&r, 1);
    u16 suite = (u16)r_n(&r, 2);
    u8 comp = (u8)r_n(&r, 1);
    rbuf exts = { NULL, 0, 0 };
    if (r.n) exts = r_vec(&r, 2);
    if (r.err || exts.err || r.n || comp) return fail(c, A_DECODE, TLS_E_DECODE);
    int is_hrr = !memcmp(random, HRR_RANDOM, 32);
    /* extensions */
    u16 sv = 0, ks_group = 0;
    const u8 *ks = NULL; size_t kslen = 0;
    int ems = 0, renego = 0;
    const u8 *cookie = NULL; size_t cookielen = 0;
    char alpn[32] = "";
    u16 seen[32]; int nseen = 0;
    while (exts.n) {
        u16 t = (u16)r_n(&exts, 2);
        rbuf e = r_vec(&exts, 2);
        if (exts.err || e.err) return fail(c, A_DECODE, TLS_E_DECODE);
        for (int i = 0; i < nseen; i++) if (seen[i] == t) return fail(c, A_ILLEGAL, TLS_E_DECODE);
        if (nseen < 32) seen[nseen++] = t;
        switch (t) {
        case 43: sv = (u16)r_n(&e, 2); break;
        case 51:
            ks_group = (u16)r_n(&e, 2);
            if (!is_hrr) { rbuf k = r_vec(&e, 2); ks = k.p; kslen = k.n; if (k.err) return fail(c, A_DECODE, TLS_E_DECODE); }
            break;
        case 44: { rbuf k = r_vec(&e, 2); cookie = k.p; cookielen = k.n; if (k.err || !k.n) return fail(c, A_DECODE, TLS_E_DECODE); break; }
        case 23: ems = 1; break;
        case 0xff01: renego = 1; if (r_n(&e, 1) != 0) return fail(c, A_HANDSHAKE_FAILURE, TLS_E_HANDSHAKE); break;
        case 16: {
            rbuf l = r_vec(&e, 2), p = r_vec(&l, 1);
            if (l.err || p.err || l.n || !p.n || p.n >= sizeof alpn) return fail(c, A_DECODE, TLS_E_DECODE);
            memcpy(alpn, p.p, p.n); alpn[p.n] = 0;
            break;
        }
        case 11: case 0: case 35: break;          /* ec_point_formats, server_name ack, session_ticket */
        default: return fail(c, A_UNSUPPORTED_EXT, TLS_E_DECODE);
        }
        if (e.err) return fail(c, A_DECODE, TLS_E_DECODE);
    }
    u16 version = sv ? sv : legacy;
    if (sv && sv != TLS_V13) return fail(c, A_ILLEGAL, TLS_E_VERSION);
    if (version < vmin(c) || version > vmax(c) || (version != TLS_V12 && version != TLS_V13))
        return fail(c, A_PROTOCOL_VERSION, TLS_E_VERSION);
    const suite_t *s = suite_by_id(suite);
    if (!s || s->ver != version || !suite_enabled(c, suite_index(s))) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    if (c->si && c->si != s) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);   /* after HRR the suite must stay */
    c->version = version;
    c->si = s;
    c->H = hash_get(s->hash);
    if (version == TLS_V13) {
        if (sid.n != (size_t)c->sidlen || memcmp(sid.p, c->sid, sid.n)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
        if (is_hrr) {
            if (c->hrr) return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);   /* only one */
            if (!ks_group && !cookie) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
            if (ks_group && (!group_enabled(c, ks_group) || ks_group == c->group)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
            c->hrr = 1;
            /* transcript: message_hash(ClientHello1), then the HRR */
            u8 h1[HASH_MAX], mh[4 + HASH_MAX];
            th_get(c, h1);
            hash_ctx *t = c->H->id == HASH_SHA384 ? &c->th384 : &c->th256;
            hash_init(t, c->H);
            mh[0] = HT_MESSAGE_HASH; mh[1] = 0; mh[2] = 0; mh[3] = (u8)c->H->size;
            memcpy(mh + 4, h1, c->H->size);
            hash_update(t, mh, 4 + c->H->size);
            hash_update(t, msg, mlen);
            if (ks_group) c->group = ks_group;
            if (cookie) { c->cookie = tls_alloc(cookielen); memcpy(c->cookie, cookie, cookielen); c->cookie_len = (u16)cookielen; }
            int rr = send_client_hello(c);
            return rr < 0 ? rr : TLS_OK;
        }
        if (!ks || ks_group != c->group) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
        th_add(c, msg, mlen);
        if (share_finish(c, ks_group, ks, kslen)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
        schedule13_handshake(c);
        set_traffic13(c, &c->rd, c->s_hs);
        c->state = ST_C13_WAIT_EE;
        return TLS_OK;
    }
    /* TLS 1.2 */
    if (is_hrr) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    if (vmax(c) >= TLS_V13 && !memcmp(random + 24, DOWNGRADE12, 8)) return fail(c, A_ILLEGAL, TLS_E_VERSION);
    if (c->hrr) return fail(c, A_ILLEGAL, TLS_E_VERSION);
    memcpy(c->srandom, random, 32);
    c->ems = ems;
    c->renego_info = renego;
    if (alpn[0]) {
        memcpy(c->alpn, alpn, sizeof alpn);
        if (check_alpn(c, c->alpn)) return fail(c, A_ILLEGAL, TLS_E_ALPN);
    }
    th_add(c, msg, mlen);
    c->state = ST_C12_WAIT_CERT;
    return TLS_OK;
}

/* ---- client: TLS 1.3 flight from the server -------------------------------------------------------------- */
static int client_encrypted_extensions(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 }, exts = r_vec(&r, 2);
    if (r.err || r.n) return fail(c, A_DECODE, TLS_E_DECODE);
    while (exts.n) {
        u16 t = (u16)r_n(&exts, 2);
        rbuf e = r_vec(&exts, 2);
        if (exts.err) return fail(c, A_DECODE, TLS_E_DECODE);
        if (t == 16) {
            rbuf l = r_vec(&e, 2), p = r_vec(&l, 1);
            if (l.err || p.err || l.n || !p.n || p.n >= sizeof c->alpn) return fail(c, A_DECODE, TLS_E_DECODE);
            memcpy(c->alpn, p.p, p.n); c->alpn[p.n] = 0;
            if (check_alpn(c, c->alpn)) return fail(c, A_ILLEGAL, TLS_E_ALPN);
        } else if (t == 43 || t == 51 || t == 44 || t == 41 || t == 13) return fail(c, A_ILLEGAL, TLS_E_DECODE);
    }
    th_add(c, msg, mlen);
    c->state = ST_C13_WAIT_CERT_CR;
    return TLS_OK;
}

static int client_certificate(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 };
    int pr = parse_certificate(c, &r);
    if (pr == -2) return fail(c, A_BAD_CERT, TLS_E_CERT);
    if (pr) return fail(c, A_DECODE, TLS_E_DECODE);
    th_add(c, msg, mlen);
    if (check_chain(c)) return c->error;
    c->state = c->version == TLS_V13 ? ST_C13_WAIT_CV : ST_C12_WAIT_SKE;
    return TLS_OK;
}

static int client_certificate_verify(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 };
    u16 scheme = (u16)r_n(&r, 2);
    rbuf sig = r_vec(&r, 2);
    if (r.err || r.n) return fail(c, A_DECODE, TLS_E_DECODE);
    u8 content[64 + 34 + HASH_MAX];
    memset(content, 0x20, 64);
    memcpy(content + 64, "TLS 1.3, server CertificateVerify", 34);   /* includes the 0 byte */
    th_get(c, content + 98);
    if (verify_sig(c, scheme, content, 98 + c->H->size, sig.p, sig.n)) return fail(c, A_DECRYPT, TLS_E_SIGNATURE);
    th_add(c, msg, mlen);
    c->state = ST_C13_WAIT_FIN;
    return TLS_OK;
}

static int client_finished13(tls_conn *c, const u8 *msg, size_t mlen)
{
    u8 expect[HASH_MAX], c_ap[HASH_MAX], s_ap[HASH_MAX];
    if (mlen != 4 + c->H->size) return fail(c, A_DECODE, TLS_E_DECODE);
    finished13(c, c->s_hs, expect);
    if (!ct_memeq(expect, msg + 4, c->H->size)) return fail(c, A_DECRYPT, TLS_E_HANDSHAKE);
    th_add(c, msg, mlen);
    schedule13_app(c, c_ap, s_ap);
    /* our flight: ChangeCipherSpec (compatibility), [empty Certificate], Finished */
    u8 ccs = 1;
    send_record(c, CT_CCS, &ccs, 1);
    set_traffic13(c, &c->wr, c->c_hs);
    if (c->cert_requested && send_certificate(c, 1) < 0) return c->error;
    wbuf m;
    hs_begin(&m, HT_FINISHED);
    u8 fin[HASH_MAX];
    finished13(c, c->c_hs, fin);
    w_bytes(&m, fin, c->H->size);
    if (send_hs(c, &m) < 0) return fail(c, A_INTERNAL, TLS_E_NOMEM);
    set_traffic13(c, &c->rd, s_ap);
    set_traffic13(c, &c->wr, c_ap);
    tls_wipe(c_ap, sizeof c_ap); tls_wipe(s_ap, sizeof s_ap);
    c->state = ST_DONE;
    return TLS_DONE;
}

/* ---- client: TLS 1.2 flight from the server ---------------------------------------------------------------- */
static int client_server_key_exchange(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 };
    const u8 *params = r.p;
    u8 ctype = (u8)r_n(&r, 1);
    u16 g = (u16)r_n(&r, 2);
    rbuf pt = r_vec(&r, 1);
    size_t plen = (size_t)(r.p - params);
    u16 scheme = (u16)r_n(&r, 2);
    rbuf sig = r_vec(&r, 2);
    if (r.err || r.n || ctype != 3) return fail(c, A_DECODE, TLS_E_DECODE);
    if (!group_enabled(c, g)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    if ((c->si->kx == KEY_EC) != (c->peer[0]->key_type == KEY_EC)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    /* signed: client_random || server_random || params */
    u8 *data = tls_alloc(64 + plen);
    if (!data) return fail(c, A_INTERNAL, TLS_E_NOMEM);
    memcpy(data, c->crandom, 32); memcpy(data + 32, c->srandom, 32); memcpy(data + 64, params, plen);
    int v12 = c->version;                        /* ECDSA in TLS 1.2: any curve with the hash of the scheme */
    c->version = TLS_V12;
    int bad;
    {
        int alg, hash, curve;
        bad = scheme_info(scheme, &alg, &hash, &curve);
        if (!bad) {
            int found = 0;
            for (size_t i = 0; i < sizeof sigschemes / sizeof sigschemes[0]; i++) if (sigschemes[i] == scheme) found = 1;
            bad = !found || ((alg == SIGALG_ECDSA) != (c->peer[0]->key_type == KEY_EC)) ||
                  x509_verify_data(c->peer[0], alg, hash, -1, data, 64 + plen, sig.p, sig.n);
            c->peer_sigscheme = scheme;
        }
    }
    c->version = (u16)v12;
    tls_free(data);
    if (bad) return fail(c, A_DECRYPT, TLS_E_SIGNATURE);
    c->group = g;
    /* our share now (it goes into ClientKeyExchange), the shared secret right away */
    u8 share[1 + 2 * EC_MAX_BYTES];
    int len;
    if (share_make(c, g, share, &len) || share_finish(c, g, pt.p, pt.n)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    memcpy(c->c_share, share, (size_t)len); c->c_share_len = len;
    th_add(c, msg, mlen);
    c->state = ST_C12_WAIT_SHD;
    return TLS_OK;
}

static int client_server_hello_done(tls_conn *c, const u8 *msg, size_t mlen)
{
    if (mlen != 4) return fail(c, A_DECODE, TLS_E_DECODE);
    th_add(c, msg, mlen);
    if (c->cert_requested && send_certificate(c, 1) < 0) return c->error;
    wbuf m;
    hs_begin(&m, HT_CLIENT_KEY_EXCHANGE);
    w_u8(&m, (u32)c->c_share_len); w_bytes(&m, c->c_share, (size_t)c->c_share_len);
    if (send_hs(c, &m) < 0) return c->error;
    keys12(c);                                   /* the session hash covers ClientKeyExchange */
    u8 ccs = 1;
    send_record(c, CT_CCS, &ccs, 1);
    c->wr.on = 1;
    u8 fin[12];
    finished12(c, 1, fin);
    hs_begin(&m, HT_FINISHED);
    w_bytes(&m, fin, 12);
    if (send_hs(c, &m) < 0) return c->error;
    c->state = ST_C12_WAIT_CCS;
    return TLS_OK;
}

static int client_finished12(tls_conn *c, const u8 *msg, size_t mlen)
{
    u8 fin[12];
    if (mlen != 16) return fail(c, A_DECODE, TLS_E_DECODE);
    finished12(c, 0, fin);
    if (!ct_memeq(fin, msg + 4, 12)) return fail(c, A_DECRYPT, TLS_E_HANDSHAKE);
    th_add(c, msg, mlen);
    c->state = ST_DONE;
    return TLS_DONE;
}

/* ---- server ------------------------------------------------------------------------------------------------- */
static u16 server_pick_sig(tls_conn *c, int tls13)
{
    const tls_privkey *k = c->cfg->key;
    static const u16 rsa13[] = { 0x0804, 0x0805, 0x0806 }, rsa12[] = { 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601 };
    if (!k) return 0;
    if (k->type == KEY_EC) {
        u16 want = k->curve == EC_P256 ? 0x0403 : 0x0503;
        for (int i = 0; i < c->nc_sigs; i++) if (c->c_sigs[i] == want) return want;
        if (!tls13) for (int i = 0; i < c->nc_sigs; i++) if (c->c_sigs[i] == 0x0403 || c->c_sigs[i] == 0x0503) return c->c_sigs[i];
        if (!c->nc_sigs && !tls13) return 0x0403;  /* TLS 1.2 default (RFC 5246 7.4.1.4.1, SHA-256 accepted widely) */
        return 0;
    }
    const u16 *list = tls13 ? rsa13 : rsa12;
    int n = tls13 ? 3 : 6;
    for (int j = 0; j < n; j++) for (int i = 0; i < c->nc_sigs; i++) if (c->c_sigs[i] == list[j]) return list[j];
    if (!c->nc_sigs && !tls13) return 0x0401;
    return 0;
}

static int server_send_flight13(tls_conn *c)
{
    wbuf m;
    hs_begin(&m, HT_SERVER_HELLO);
    w_u16(&m, TLS_V12);
    w_bytes(&m, c->srandom, 32);
    w_u8(&m, (u32)c->sidlen); w_bytes(&m, c->sid, (size_t)c->sidlen);
    w_u16(&m, c->si->id); w_u8(&m, 0);
    size_t e = w_open(&m, 2);
    w_u16(&m, 43); w_u16(&m, 2); w_u16(&m, TLS_V13);
    u8 share[1 + 2 * EC_MAX_BYTES];
    int len;
    if (share_make(c, c->group, share, &len) || share_finish(c, c->group, c->c_share, (size_t)c->c_share_len)) {
        w_free(&m);
        return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    }
    w_u16(&m, 51); w_u16(&m, (u32)len + 4); w_u16(&m, c->group); w_u16(&m, (u32)len); w_bytes(&m, share, (size_t)len);
    w_close(&m, e, 2);
    if (send_hs(c, &m) < 0) return c->error;
    schedule13_handshake(c);
    if (c->sidlen && !c->sent_ccs) { u8 ccs = 1; send_record(c, CT_CCS, &ccs, 1); c->sent_ccs = 1; }
    set_traffic13(c, &c->wr, c->s_hs);
    set_traffic13(c, &c->rd, c->c_hs);
    hs_begin(&m, HT_ENCRYPTED_EXTENSIONS);
    e = w_open(&m, 2);
    if (c->alpn[0]) { w_u16(&m, 16); size_t a = w_open(&m, 2); put_alpn(&m, c->alpn); w_close(&m, a, 2); }
    w_close(&m, e, 2);
    if (send_hs(c, &m) < 0 || send_certificate(c, 0) < 0) return c->error;
    /* CertificateVerify */
    u8 content[64 + 34 + HASH_MAX], sig[1024];
    size_t slen;
    memset(content, 0x20, 64);
    memcpy(content + 64, "TLS 1.3, server CertificateVerify", 34);
    th_get(c, content + 98);
    if (sign_data(c, c->sig_choice, content, 98 + c->H->size, sig, &slen)) return fail(c, A_INTERNAL, TLS_E_INTERNAL);
    hs_begin(&m, HT_CERTIFICATE_VERIFY);
    w_u16(&m, c->sig_choice); w_u16(&m, (u32)slen); w_bytes(&m, sig, slen);
    if (send_hs(c, &m) < 0) return c->error;
    u8 fin[HASH_MAX];
    finished13(c, c->s_hs, fin);
    hs_begin(&m, HT_FINISHED);
    w_bytes(&m, fin, c->H->size);
    if (send_hs(c, &m) < 0) return c->error;
    u8 c_ap[HASH_MAX], s_ap[HASH_MAX];
    schedule13_app(c, c_ap, s_ap);
    memcpy(c->hs_secret, c_ap, c->H->size);      /* kept until the client's Finished */
    set_traffic13(c, &c->wr, s_ap);
    tls_wipe(s_ap, sizeof s_ap);
    c->state = ST_S13_WAIT_FIN;
    return TLS_OK;
}

static int server_send_flight12(tls_conn *c)
{
    wbuf m;
    tls_random(c->srandom, 32);
    if (vmax(c) >= TLS_V13) memcpy(c->srandom + 24, DOWNGRADE12, 8);   /* RFC 8446 4.1.3 */
    hs_begin(&m, HT_SERVER_HELLO);
    w_u16(&m, TLS_V12);
    w_bytes(&m, c->srandom, 32);
    w_u8(&m, 0);                                 /* no session id: no resumption */
    w_u16(&m, c->si->id); w_u8(&m, 0);
    size_t e = w_open(&m, 2);
    if (c->ems) { w_u16(&m, 23); w_u16(&m, 0); }
    if (c->c_renego) { w_u16(&m, 0xff01); w_u16(&m, 1); w_u8(&m, 0); }
    w_u16(&m, 11); w_u16(&m, 2); w_u8(&m, 1); w_u8(&m, 0);
    if (c->alpn[0]) { w_u16(&m, 16); size_t a = w_open(&m, 2); put_alpn(&m, c->alpn); w_close(&m, a, 2); }
    w_close(&m, e, 2);
    if (send_hs(c, &m) < 0 || send_certificate(c, 0) < 0) return c->error;
    /* ServerKeyExchange */
    u8 share[1 + 2 * EC_MAX_BYTES], sig[1024];
    int len;
    size_t slen;
    if (share_make(c, c->group, share, &len)) return fail(c, A_INTERNAL, TLS_E_INTERNAL);
    u8 *data = tls_alloc(64 + 4 + (size_t)len);
    memcpy(data, c->crandom, 32); memcpy(data + 32, c->srandom, 32);
    data[64] = 3; data[65] = (u8)(c->group >> 8); data[66] = (u8)c->group; data[67] = (u8)len;
    memcpy(data + 68, share, (size_t)len);
    int sr = sign_data(c, c->sig_choice, data, 68 + (size_t)len, sig, &slen);
    tls_free(data);
    if (sr) return fail(c, A_INTERNAL, TLS_E_INTERNAL);
    hs_begin(&m, HT_SERVER_KEY_EXCHANGE);
    w_u8(&m, 3); w_u16(&m, c->group); w_u8(&m, (u32)len); w_bytes(&m, share, (size_t)len);
    w_u16(&m, c->sig_choice); w_u16(&m, (u32)slen); w_bytes(&m, sig, slen);
    if (send_hs(c, &m) < 0) return c->error;
    hs_begin(&m, HT_SERVER_HELLO_DONE);
    if (send_hs(c, &m) < 0) return c->error;
    c->state = ST_S12_WAIT_CKE;
    return TLS_OK;
}

static int server_client_hello(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 };
    u16 legacy = (u16)r_n(&r, 2);
    const u8 *random = r_bytes(&r, 32);
    rbuf sid = r_vec(&r, 1), cs = r_vec(&r, 2), comp = r_vec(&r, 1), exts = { NULL, 0, 0 };
    if (r.n) exts = r_vec(&r, 2);
    if (r.err || r.n || sid.n > 32 || cs.n < 2 || (cs.n & 1) || !comp.n) return fail(c, A_DECODE, TLS_E_DECODE);
    int null_comp = 0;
    for (size_t i = 0; i < comp.n; i++) if (!comp.p[i]) null_comp = 1;
    if (!null_comp) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    int second = c->hrr;                          /* ClientHello after our HelloRetryRequest */
    if (!second) { memcpy(c->crandom, random, 32); memcpy(c->sid, sid.p, sid.n); c->sidlen = (int)sid.n; }
    c->c_v13 = c->c_v12 = 0; c->c_share_len = 0; c->nc_groups = 0; c->nc_sigs = 0;
    int has_sv = 0, has_ks = 0;
    while (exts.n) {
        u16 t = (u16)r_n(&exts, 2);
        rbuf e = r_vec(&exts, 2);
        if (exts.err) return fail(c, A_DECODE, TLS_E_DECODE);
        switch (t) {
        case 0: {
            rbuf l = r_vec(&e, 2);
            while (l.n && !l.err) {
                u8 ty = (u8)r_n(&l, 1);
                rbuf nm = r_vec(&l, 2);
                if (!ty && !nm.err && nm.n < sizeof c->sni) { memcpy(c->sni, nm.p, nm.n); c->sni[nm.n] = 0; }
            }
            break;
        }
        case 10: { rbuf l = r_vec(&e, 2); while (l.n >= 2 && c->nc_groups < 16) c->c_groups[c->nc_groups++] = (u16)r_n(&l, 2); break; }
        case 13: { rbuf l = r_vec(&e, 2); while (l.n >= 2 && c->nc_sigs < 32) c->c_sigs[c->nc_sigs++] = (u16)r_n(&l, 2); break; }
        case 16: {
            rbuf l = r_vec(&e, 2);
            c->c_alpn_pick[0] = 0;
            /* the server's preference (cfg->alpn order) among what the client offers */
            const char *list = c->cfg->alpn;
            for (const char *q = list; q && *q && !c->c_alpn_pick[0]; ) {
                const char *en = q;
                while (*en && *en != ',') en++;
                rbuf l2 = l;
                while (l2.n && !l2.err) {
                    rbuf p = r_vec(&l2, 1);
                    if (!p.err && p.n == (size_t)(en - q) && !memcmp(p.p, q, p.n) && p.n < sizeof c->c_alpn_pick) {
                        memcpy(c->c_alpn_pick, p.p, p.n); c->c_alpn_pick[p.n] = 0; break;
                    }
                }
                q = *en ? en + 1 : en;
            }
            if (!c->c_alpn_pick[0] && list && *list) return fail(c, A_NO_ALPN, TLS_E_ALPN);
            break;
        }
        case 23: c->c_ems = 1; break;
        case 0xff01: c->c_renego = 1; break;
        case 43: {
            rbuf l = r_vec(&e, 1);
            has_sv = 1;
            while (l.n >= 2) { u16 v = (u16)r_n(&l, 2); if (v == TLS_V13) c->c_v13 = 1; if (v == TLS_V12) c->c_v12 = 1; }
            break;
        }
        case 51: {
            rbuf l = r_vec(&e, 2);
            has_ks = 1;
            /* the first share of a group we take, in our order */
            for (size_t gi = 0; gi < sizeof groups / sizeof groups[0] && !c->c_share_len; gi++) {
                rbuf l2 = l;
                while (l2.n && !l2.err) {
                    u16 g = (u16)r_n(&l2, 2);
                    rbuf k = r_vec(&l2, 2);
                    if (!k.err && g == groups[gi] && group_enabled(c, g) && k.n <= sizeof c->c_share) {
                        memcpy(c->c_share, k.p, k.n); c->c_share_len = (int)k.n; c->c_share_group = g; break;
                    }
                }
            }
            break;
        }
        }
    }
    for (size_t i = 0; i < cs.n; i += 2) if (cs.p[i] == 0x00 && cs.p[i + 1] == 0xFF) c->c_renego = 1;
    if (!has_sv) c->c_v12 = legacy >= TLS_V12;
    if (c->c_alpn_pick[0]) memcpy(c->alpn, c->c_alpn_pick, sizeof c->alpn);
    int use13 = c->c_v13 && vmax(c) >= TLS_V13 && vmin(c) <= TLS_V13;
    int use12 = !use13 && c->c_v12 && vmin(c) <= TLS_V12 && vmax(c) >= TLS_V12;
    if (second && !use13) return fail(c, A_ILLEGAL, TLS_E_VERSION);
    if (!use13 && !use12) return fail(c, A_PROTOCOL_VERSION, TLS_E_VERSION);
    c->version = use13 ? TLS_V13 : TLS_V12;
    /* suite: ours first among what the client offers, matching our key type */
    int order[NSUITES];
    suite_order(order);
    const suite_t *pick = NULL;
    for (int k = 0; k < NSUITES && !pick; k++) {
        const suite_t *s = &suites[order[k]];
        if (!suite_enabled(c, order[k]) || s->ver != c->version) continue;
        if (s->kx && (!c->cfg->key || s->kx != c->cfg->key->type)) continue;
        for (size_t i = 0; i < cs.n; i += 2) if ((u16)(cs.p[i] << 8 | cs.p[i + 1]) == s->id) { pick = s; break; }
    }
    if (!pick || (second && pick != c->si)) return fail(c, A_HANDSHAKE_FAILURE, TLS_E_HANDSHAKE);
    c->si = pick;
    c->H = hash_get(pick->hash);
    c->sig_choice = server_pick_sig(c, use13);
    if (!c->sig_choice) return fail(c, A_HANDSHAKE_FAILURE, TLS_E_HANDSHAKE);
    if (use13) {
        if (!has_ks) return fail(c, A_MISSING_EXT, TLS_E_HANDSHAKE);
        if (!c->c_share_len) {
            /* HelloRetryRequest for a group both sides support */
            u16 g = 0;
            for (size_t gi = 0; gi < sizeof groups / sizeof groups[0] && !g; gi++)
                for (int i = 0; i < c->nc_groups; i++) if (c->c_groups[i] == groups[gi] && group_enabled(c, groups[gi])) { g = groups[gi]; break; }
            if (!g || second) return fail(c, A_HANDSHAKE_FAILURE, TLS_E_HANDSHAKE);
            u8 h1[HASH_MAX], mh[4 + HASH_MAX];
            th_add(c, msg, mlen);
            th_get(c, h1);
            hash_ctx *t = c->H->id == HASH_SHA384 ? &c->th384 : &c->th256;
            hash_init(t, c->H);
            mh[0] = HT_MESSAGE_HASH; mh[1] = 0; mh[2] = 0; mh[3] = (u8)c->H->size;
            memcpy(mh + 4, h1, c->H->size);
            hash_update(t, mh, 4 + c->H->size);
            wbuf m;
            hs_begin(&m, HT_SERVER_HELLO);
            w_u16(&m, TLS_V12); w_bytes(&m, HRR_RANDOM, 32);
            w_u8(&m, (u32)c->sidlen); w_bytes(&m, c->sid, (size_t)c->sidlen);
            w_u16(&m, pick->id); w_u8(&m, 0);
            size_t e = w_open(&m, 2);
            w_u16(&m, 43); w_u16(&m, 2); w_u16(&m, TLS_V13);
            w_u16(&m, 51); w_u16(&m, 2); w_u16(&m, g);
            w_close(&m, e, 2);
            if (send_hs(c, &m) < 0) return c->error;
            if (c->sidlen) { u8 ccs = 1; send_record(c, CT_CCS, &ccs, 1); c->sent_ccs = 1; }
            c->hrr = 1;
            c->hrr_group = g;
            return TLS_OK;                        /* wait for ClientHello 2 */
        }
        if (second && c->c_share_group != c->hrr_group) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
        c->group = c->c_share_group;
        th_add(c, msg, mlen);
        tls_random(c->srandom, 32);
        return server_send_flight13(c);
    }
    /* TLS 1.2: ECDHE group from supported_groups (default secp256r1 if the list is missing) */
    u16 g = 0;
    for (size_t gi = 0; gi < sizeof groups / sizeof groups[0] && !g; gi++)
        for (int i = 0; i < c->nc_groups; i++) if (c->c_groups[i] == groups[gi] && group_enabled(c, groups[gi])) { g = groups[gi]; break; }
    if (!c->nc_groups && group_enabled(c, G_P256)) g = G_P256;
    if (!g) return fail(c, A_HANDSHAKE_FAILURE, TLS_E_HANDSHAKE);
    c->group = g;
    c->ems = c->c_ems;
    th_add(c, msg, mlen);
    return server_send_flight12(c);
}

static int server_client_key_exchange(tls_conn *c, const u8 *msg, size_t mlen)
{
    rbuf r = { msg + 4, mlen - 4, 0 }, pt = r_vec(&r, 1);
    if (r.err || r.n) return fail(c, A_DECODE, TLS_E_DECODE);
    if (share_finish(c, c->group, pt.p, pt.n)) return fail(c, A_ILLEGAL, TLS_E_HANDSHAKE);
    th_add(c, msg, mlen);
    keys12(c);
    c->state = ST_S12_WAIT_CCS;
    return TLS_OK;
}

static int server_finished12(tls_conn *c, const u8 *msg, size_t mlen)
{
    u8 fin[12];
    if (mlen != 16) return fail(c, A_DECODE, TLS_E_DECODE);
    finished12(c, 1, fin);
    if (!ct_memeq(fin, msg + 4, 12)) return fail(c, A_DECRYPT, TLS_E_HANDSHAKE);
    th_add(c, msg, mlen);
    u8 ccs = 1;
    send_record(c, CT_CCS, &ccs, 1);
    c->wr.on = 1;
    finished12(c, 0, fin);
    wbuf m;
    hs_begin(&m, HT_FINISHED);
    w_bytes(&m, fin, 12);
    if (send_hs(c, &m) < 0) return c->error;
    c->state = ST_DONE;
    return TLS_DONE;
}

static int server_finished13(tls_conn *c, const u8 *msg, size_t mlen)
{
    u8 expect[HASH_MAX];
    if (mlen != 4 + c->H->size) return fail(c, A_DECODE, TLS_E_DECODE);
    finished13(c, c->c_hs, expect);
    if (!ct_memeq(expect, msg + 4, c->H->size)) return fail(c, A_DECRYPT, TLS_E_HANDSHAKE);
    th_add(c, msg, mlen);
    set_traffic13(c, &c->rd, c->hs_secret);      /* the client application secret kept there */
    tls_wipe(c->hs_secret, sizeof c->hs_secret);
    c->state = ST_DONE;
    return TLS_DONE;
}

/* ---- dispatch ------------------------------------------------------------------------------------------------ */
static int handle_message(tls_conn *c, const u8 *msg, size_t mlen)
{
    u8 t = msg[0];
    switch (c->state) {
    case ST_C_WAIT_SH: if (t == HT_SERVER_HELLO) return client_server_hello(c, msg, mlen); break;
    case ST_C13_WAIT_EE: if (t == HT_ENCRYPTED_EXTENSIONS) return client_encrypted_extensions(c, msg, mlen); break;
    case ST_C13_WAIT_CERT_CR:
        if (t == HT_CERTIFICATE_REQUEST) { c->cert_requested = 1; th_add(c, msg, mlen); c->state = ST_C13_WAIT_CERT; return TLS_OK; }
        /* fall through */
    case ST_C13_WAIT_CERT: if (t == HT_CERTIFICATE) return client_certificate(c, msg, mlen); break;
    case ST_C13_WAIT_CV: if (t == HT_CERTIFICATE_VERIFY) return client_certificate_verify(c, msg, mlen); break;
    case ST_C13_WAIT_FIN: if (t == HT_FINISHED) return client_finished13(c, msg, mlen); break;
    case ST_C12_WAIT_CERT: if (t == HT_CERTIFICATE) return client_certificate(c, msg, mlen); break;
    case ST_C12_WAIT_SKE: if (t == HT_SERVER_KEY_EXCHANGE) return client_server_key_exchange(c, msg, mlen); break;
    case ST_C12_WAIT_SHD:
        if (t == HT_CERTIFICATE_REQUEST && !c->cert_requested) { c->cert_requested = 1; th_add(c, msg, mlen); return TLS_OK; }
        if (t == HT_SERVER_HELLO_DONE) return client_server_hello_done(c, msg, mlen);
        break;
    case ST_C12_WAIT_CCS:
        if (t == HT_NEW_SESSION_TICKET) { th_add(c, msg, mlen); return TLS_OK; }   /* only if offered; accept and ignore */
        break;
    case ST_C12_WAIT_FIN: if (t == HT_FINISHED) return client_finished12(c, msg, mlen); break;
    case ST_S_WAIT_CH: if (t == HT_CLIENT_HELLO) return server_client_hello(c, msg, mlen); break;
    case ST_S12_WAIT_CKE:
        if (t == HT_CLIENT_KEY_EXCHANGE) return server_client_key_exchange(c, msg, mlen);
        break;
    case ST_S12_WAIT_FIN: if (t == HT_FINISHED) return server_finished12(c, msg, mlen); break;
    case ST_S13_WAIT_FIN:
        if (t == HT_FINISHED) return server_finished13(c, msg, mlen);
        break;
    }
    return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
}

/* decrypt one record in place: type, plaintext; TLS_NEED_MORE if incomplete */
static int open_record(tls_conn *c, u8 *buf, size_t len, size_t *used, u8 *type, u8 **plain, size_t *plen)
{
    if (len < 5) return TLS_NEED_MORE;
    size_t rlen = (size_t)buf[3] << 8 | buf[4];
    if (buf[1] != 3) return fail(c, A_DECODE, TLS_E_DECODE);
    if (rlen > TLS_MAX_PLAIN + 2048) return fail(c, A_OVERFLOW, TLS_E_DECODE);
    if (len < 5 + rlen) return TLS_NEED_MORE;
    *used = 5 + rlen;
    *type = buf[0];
    dirkey *d = &c->rd;
    if (!d->on || (c->version == TLS_V13 && buf[0] == CT_CCS)) {
        if (d->on && !(rlen == 1 && buf[5] == 1)) return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
        if (rlen > TLS_MAX_PLAIN) return fail(c, A_OVERFLOW, TLS_E_DECODE);
        *plain = buf + 5; *plen = rlen;
        return TLS_DATA;
    }
    u8 nonce[12];
    if (c->version == TLS_V13) {
        if (buf[0] != CT_APP || rlen < 17 || rlen > TLS_MAX_PLAIN + 256) return fail(c, rlen > TLS_MAX_PLAIN + 256 ? A_OVERFLOW : A_UNEXPECTED, TLS_E_DECODE);
        nonce_for(d, 1, nonce);
        if (aead_open(d, nonce, buf, 5, buf + 5, rlen - 16, buf + 5 + rlen - 16)) return fail(c, A_BAD_MAC, TLS_E_BAD_MAC);
        d->seq++;
        size_t n = rlen - 16;
        while (n && !buf[5 + n - 1]) n--;         /* padding */
        if (!n) return fail(c, A_UNEXPECTED, TLS_E_DECODE);
        *type = buf[5 + n - 1];
        *plain = buf + 5; *plen = n - 1;
        if (*plen > TLS_MAX_PLAIN) return fail(c, A_OVERFLOW, TLS_E_DECODE);
        return TLS_DATA;
    }
    size_t ex = d->aead == AEAD_GCM ? 8 : 0;
    if (rlen < ex + 16) return fail(c, A_BAD_MAC, TLS_E_BAD_MAC);
    size_t clen = rlen - ex - 16;
    if (clen > TLS_MAX_PLAIN) return fail(c, A_OVERFLOW, TLS_E_DECODE);
    u8 aad[13];
    st64be(aad, d->seq); aad[8] = buf[0]; aad[9] = 3; aad[10] = 3; aad[11] = (u8)(clen >> 8); aad[12] = (u8)clen;
    nonce_for(d, 0, nonce);
    if (ex) memcpy(nonce + 4, buf + 5, 8);
    if (aead_open(d, nonce, aad, 13, buf + 5 + ex, clen, buf + 5 + ex + clen)) return fail(c, A_BAD_MAC, TLS_E_BAD_MAC);
    d->seq++;
    *plain = buf + 5 + ex; *plen = clen;
    return TLS_DATA;
}

static int handle_alert(tls_conn *c, const u8 *p, size_t n)
{
    if (n != 2) return fail(c, A_DECODE, TLS_E_DECODE);
    c->alert_recv = 1;
    c->last_alert = p[1];
    if (p[1] == A_CLOSE_NOTIFY) { c->closed = 1; return TLS_CLOSED; }
    if (p[0] == 1 && c->version == TLS_V12) return TLS_AGAIN;   /* a warning (e.g. no_renegotiation) */
    c->state = ST_ERROR;
    c->error = TLS_E_PEER_ALERT;
    c->alert_sent = 1;                            /* never answer a fatal alert */
    return c->error;
}

/* handshake bytes of one record: reassemble, handle every whole message */
static int handshake_bytes(tls_conn *c, const u8 *p, size_t n)
{
    if (c->hs_len + n > c->hs_cap) {
        size_t nc = c->hs_cap ? c->hs_cap : 4096;
        while (nc < c->hs_len + n) nc *= 2;
        if (nc > 256 * 1024) return fail(c, A_DECODE, TLS_E_DECODE);
        u8 *np = tls_realloc(c->hs, nc);
        if (!np) return fail(c, A_INTERNAL, TLS_E_NOMEM);
        c->hs = np; c->hs_cap = nc;
    }
    memcpy(c->hs + c->hs_len, p, n);
    c->hs_len += n;
    size_t off = 0;
    int r = TLS_OK;
    while (c->hs_len - off >= 4) {
        size_t ml = (size_t)c->hs[off + 1] << 16 | (size_t)c->hs[off + 2] << 8 | c->hs[off + 3];
        if (ml > 128 * 1024) { r = fail(c, A_DECODE, TLS_E_DECODE); break; }
        if (c->hs_len - off < 4 + ml) break;
        int keyed_before = c->rd.on;
        r = handle_message(c, c->hs + off, 4 + ml);
        off += 4 + ml;
        if (r < 0 || r == TLS_DONE) break;
        /* a key change must happen on a record boundary (RFC 8446 5.1) */
        if (keyed_before != c->rd.on && off < c->hs_len) { r = fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED); break; }
    }
    if (r == TLS_DONE && off < c->hs_len) return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
    memmove(c->hs, c->hs + off, c->hs_len - off);
    c->hs_len -= off;
    return r;
}

int tls_feed(tls_conn *c, const u8 *in, size_t len, size_t *used)
{
    *used = 0;
    if (c->state == ST_ERROR) return c->error;
    if (c->state == ST_DONE) return TLS_DONE;
    if (c->state == ST_START) {
        if (!c->server) return TLS_E_STATE;
        c->state = ST_S_WAIT_CH;
    }
    /* records are decrypted in a copy: the caller's buffer stays untouched */
    static const size_t MAXREC = 5 + TLS_MAX_PLAIN + 2048;
    u8 *tmp = tls_alloc(MAXREC);
    if (!tmp) return TLS_E_NOMEM;
    int r = TLS_OK;
    while (c->state != ST_DONE && c->state != ST_ERROR) {
        if (len - *used < 5) break;
        size_t rlen = (size_t)in[*used + 3] << 8 | in[*used + 4];
        if (5 + rlen > MAXREC) { r = fail(c, A_OVERFLOW, TLS_E_DECODE); break; }
        if (len - *used < 5 + rlen) break;
        memcpy(tmp, in + *used, 5 + rlen);
        size_t u;
        u8 type, *pl;
        size_t pn;
        r = open_record(c, tmp, 5 + rlen, &u, &type, &pl, &pn);
        if (r < 0) break;
        *used += u;
        if (type == CT_HANDSHAKE) {
            if (!pn) { r = fail(c, A_UNEXPECTED, TLS_E_DECODE); break; }
            r = handshake_bytes(c, pl, pn);
        } else if (type == CT_ALERT) {
            r = handle_alert(c, pl, pn);
            if (r == TLS_CLOSED) { r = fail(c, -1, TLS_E_PEER_ALERT); break; }
            if (r == TLS_AGAIN) r = TLS_OK;
        } else if (type == CT_CCS) {
            if (pn != 1 || pl[0] != 1 || c->hs_len) { r = fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED); break; }
            if (c->version == TLS_V13 || (c->state == ST_C_WAIT_SH && c->hrr) || c->state == ST_S_WAIT_CH) {
                if (c->ccs_seen++) { r = fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED); break; }   /* compatibility CCS: once */
                r = TLS_OK;
            } else if (c->state == ST_C12_WAIT_CCS) { c->rd.on = 1; c->state = ST_C12_WAIT_FIN; r = TLS_OK; }
            else if (c->state == ST_S12_WAIT_CCS) { c->rd.on = 1; c->state = ST_S12_WAIT_FIN; r = TLS_OK; }
            else { r = fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED); break; }
        } else { r = fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED); break; }
        if (r < 0 || r == TLS_DONE) break;
    }
    tls_wipe(tmp, MAXREC);
    tls_free(tmp);
    return r < 0 ? r : c->state == ST_DONE ? TLS_DONE : TLS_OK;
}

/* ---- application data ---------------------------------------------------------------------------------------- */
int tls_seal(tls_conn *c, const void *data, size_t len)
{
    if (c->state != ST_DONE) return c->state == ST_ERROR ? c->error : TLS_E_STATE;
    return send_record(c, CT_APP, data, len);
}

int tls_seal_parts(tls_conn *c, u8 *hdr, u8 *data, size_t len, u8 *trailer, size_t *tlen)
{
    if (c->state != ST_DONE) return c->state == ST_ERROR ? c->error : TLS_E_STATE;
    if (len > TLS_MAX_PLAIN) return TLS_E_STATE;
    seal_inplace(c, CT_APP, hdr, data, len, trailer, tlen);
    return 0;
}

static int post_handshake(tls_conn *c, const u8 *p, size_t n)
{
    if (c->version != TLS_V13) {
        if (n >= 4 && p[0] == 0) return TLS_AGAIN;   /* HelloRequest: renegotiation is refused silently (RFC 5746) */
        return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
    }
    /* whole messages only (tickets are small; split ones are refused) */
    while (n) {
        if (n < 4) return fail(c, A_UNEXPECTED, TLS_E_DECODE);
        size_t ml = (size_t)p[1] << 16 | (size_t)p[2] << 8 | p[3];
        if (n < 4 + ml) return fail(c, A_UNEXPECTED, TLS_E_DECODE);
        if (p[0] == HT_NEW_SESSION_TICKET && !c->server) { /* resumption is not supported: ignore */ }
        else if (p[0] == HT_KEY_UPDATE && ml == 1 && p[4] <= 1) {
            u8 ns[HASH_MAX];
            hkdf_expand_label(c->H, c->rd.secret, "traffic upd", NULL, 0, ns, c->H->size);
            set_traffic13(c, &c->rd, ns);
            if (p[4] == 1) {                      /* update_requested: answer, then use new write keys */
                u8 ku[5] = { HT_KEY_UPDATE, 0, 0, 1, 0 };
                send_record(c, CT_HANDSHAKE, ku, 5);
                hkdf_expand_label(c->H, c->wr.secret, "traffic upd", NULL, 0, ns, c->H->size);
                set_traffic13(c, &c->wr, ns);
            }
            tls_wipe(ns, sizeof ns);
        } else return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
        p += 4 + ml; n -= 4 + ml;
    }
    return TLS_AGAIN;
}

int tls_open(tls_conn *c, u8 *buf, size_t len, size_t *used, u8 **plain, size_t *plen)
{
    *used = 0; *plain = NULL; *plen = 0;
    if (c->state == ST_ERROR) return c->error;
    if (c->closed) return TLS_CLOSED;
    if (c->state != ST_DONE) return TLS_E_STATE;
    u8 type;
    u8 *p;
    size_t n;
    int r = open_record(c, buf, len, used, &type, &p, &n);
    if (r != TLS_DATA) return r;
    switch (type) {
    case CT_APP: *plain = p; *plen = n; return n ? TLS_DATA : TLS_AGAIN;
    case CT_ALERT: r = handle_alert(c, p, n); return r == TLS_AGAIN ? TLS_AGAIN : r;
    case CT_HANDSHAKE: return post_handshake(c, p, n);
    case CT_CCS: return c->version == TLS_V13 ? fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED) : fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
    }
    return fail(c, A_UNEXPECTED, TLS_E_UNEXPECTED);
}

int tls_key_update(tls_conn *c, int request)
{
    if (c->state != ST_DONE || c->version != TLS_V13) return TLS_E_STATE;
    u8 ku[5] = { HT_KEY_UPDATE, 0, 0, 1, (u8)(request ? 1 : 0) }, ns[HASH_MAX];
    int r = send_record(c, CT_HANDSHAKE, ku, 5);
    hkdf_expand_label(c->H, c->wr.secret, "traffic upd", NULL, 0, ns, c->H->size);
    set_traffic13(c, &c->wr, ns);
    tls_wipe(ns, sizeof ns);
    return r;
}

int tls_close_notify(tls_conn *c)
{
    if (c->alert_sent || c->state == ST_ERROR) return 0;
    send_alert(c, 1, A_CLOSE_NOTIFY);
    return 0;
}

/* ---- life cycle and information ------------------------------------------------------------------------------- */
tls_conn *tls_new(const tls_config *cfg)
{
    tls_conn *c = tls_alloc(sizeof *c);
    if (!c) return NULL;
    memset(c, 0, sizeof *c);
    c->cfg = cfg;
    c->server = cfg->server;
    hash_init(&c->th256, hash_get(HASH_SHA256));
    hash_init(&c->th384, hash_get(HASH_SHA384));
    c->state = ST_START;
    return c;
}

void tls_conn_free(tls_conn *c)
{
    if (!c) return;
    drop_peer(c);
    tls_free(c->hs);
    tls_free(c->cookie);
    w_free(&c->out);
    tls_wipe(c, sizeof *c);
    tls_free(c);
}

int tls_handshake_done(const tls_conn *c) { return c->state == ST_DONE; }

void tls_get_info(const tls_conn *c, tls_info *i)
{
    memset(i, 0, sizeof *i);
    i->version = c->version;
    if (c->si) {
        i->suite = c->si->id; i->suite_name = c->si->name;
        i->cipher_bits = c->si->keylen * 8; i->aead = c->si->aead; i->hash = c->si->hash;
    }
    i->group = c->group;
    i->group_name = c->group == G_X25519 ? "x25519" : c->group == G_P256 ? "secp256r1" : c->group == G_P384 ? "secp384r1" : "";
    i->sigscheme = c->server ? c->sig_choice : c->peer_sigscheme;
    i->ems = c->ems;
    i->hrr = c->hrr;
    memcpy(i->alpn, c->alpn, sizeof i->alpn);
    memcpy(i->sni, c->sni, sizeof i->sni);
}

int tls_peer_certs(const tls_conn *c, x509 *const **certs) { *certs = c->peer; return c->npeer; }
const x509_chain *tls_verify_result(const tls_conn *c) { return c->chain_checked ? &c->chain : NULL; }
int tls_last_alert(const tls_conn *c, int *sent) { if (sent) *sent = c->alert_sent && !c->alert_recv; return c->last_alert; }

int tls_export_keying(tls_conn *c, const char *label, const u8 *ctx, size_t clen, u8 *out, size_t olen)
{
    if (c->state != ST_DONE) return -1;
    if (c->version == TLS_V13) {
        u8 secret[HASH_MAX], hc[HASH_MAX], empty[HASH_MAX];
        hash_once(c->H, "", 0, empty);
        hkdf_expand_label(c->H, c->exporter, label, empty, c->H->size, secret, c->H->size);
        hash_once(c->H, ctx ? ctx : (const u8 *)"", ctx ? clen : 0, hc);
        hkdf_expand_label(c->H, secret, "exporter", hc, c->H->size, out, olen);
        return 0;
    }
    u8 *seed = tls_alloc(64 + 2 + clen);
    memcpy(seed, c->crandom, 32); memcpy(seed + 32, c->srandom, 32);
    size_t sl = 64;
    if (ctx) { seed[64] = (u8)(clen >> 8); seed[65] = (u8)clen; memcpy(seed + 66, ctx, clen); sl += 2 + clen; }
    tls12_prf(c->H, c->master, 48, label, seed, sl, out, olen);
    tls_free(seed);
    return 0;
}
