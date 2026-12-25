/*
 * tls.h - the Portals TLS engine: TLS 1.3 (RFC 8446) and TLS 1.2 (RFC 5246,
 * RFC 7627 extended master secret, RFC 5746 secure renegotiation indication;
 * renegotiation itself is refused), client and server, written for Portals.
 *
 *   TLS 1.3: TLS_AES_128_GCM_SHA256, TLS_AES_256_GCM_SHA384,
 *            TLS_CHACHA20_POLY1305_SHA256; key exchange X25519, secp256r1,
 *            secp384r1 (HelloRetryRequest when the server wants another
 *            group); signatures ECDSA P-256/P-384, RSA-PSS (rsae).
 *   TLS 1.2: ECDHE-ECDSA / ECDHE-RSA with AES-128-GCM, AES-256-GCM,
 *            CHACHA20-POLY1305; RSA PKCS #1 v1.5 and PSS, ECDSA.
 *   SNI, ALPN, certificate path validation (x509.h) with host name checks.
 *   Session resumption with tickets and session ids (tls_session), client
 *   certificates on both sides, OCSP stapling (the client asks and keeps the
 *   answer: revoke.c checks it). No 0-RTT.
 *
 * The engine does no I/O. Bytes from the peer go in with tls_feed (handshake)
 * or tls_open (one record, decrypted in place: what Schannel's DecryptMessage
 * needs); bytes for the peer collect in an output buffer (tls_output). So the
 * same code serves SSPI (InitializeSecurityContext tokens), sockets
 * (WinHTTP/WinINet, tls_sock below) and the host tests.
 */
#ifndef PORTALS_TLS_TLS_H
#define PORTALS_TLS_TLS_H
#include "x509.h"

#define TLS_V12 0x0303
#define TLS_V13 0x0304

/* results (negative: the connection failed; an alert was queued for the peer) */
enum {
    TLS_OK = 0,              /* tls_feed: need more input (send what tls_output has first) */
    TLS_DONE = 1,            /* tls_feed: handshake complete */
    TLS_DATA = 2,            /* tls_open: application data */
    TLS_AGAIN = 3,           /* tls_open: a record without data was handled (ticket, key update, empty) */
    TLS_NEED_MORE = 4,       /* tls_open: not a whole record yet */
    TLS_CLOSED = 5,          /* tls_open: the peer sent close_notify */
    TLS_E_INTERNAL = -1, TLS_E_DECODE = -2, TLS_E_UNEXPECTED = -3, TLS_E_HANDSHAKE = -4, TLS_E_BAD_MAC = -5,
    TLS_E_CERT = -6, TLS_E_PEER_ALERT = -7, TLS_E_SIGNATURE = -8, TLS_E_VERSION = -9, TLS_E_NOMEM = -10,
    TLS_E_STATE = -11, TLS_E_ALPN = -12
};
const char *tls_error_name(int e);

/* certificate checking of the client */
#define TLS_VERIFY_NONE  0   /* accept anything (the caller checks, e.g. Schannel manual validation) */
#define TLS_VERIFY_CHAIN 1   /* path to a root of cfg->roots, validity, usage, constraints and the host name */

/* what a client keeps to get in again without certificates and signatures. Used once in TLS 1.3 (RFC 8446 C.4). */
typedef struct tls_session {
    u16 version, suite;
    int ems;
    u8 secret[48]; int slen;                /* TLS 1.3: the PSK; TLS 1.2: the master secret */
    u8 *ticket; size_t tlen;
    u8 sid[32]; int sidlen;
    u32 lifetime, age_add;                  /* seconds */
    s64 born;                               /* tls_time() */
    char name[256], alpn[32];
    int ncerts; struct { u8 *p; size_t n; } cert[X509_MAX_CHAIN];      /* the server's, so that they can be checked again */
} tls_session;
void tls_session_free(tls_session *s);
int  tls_session_usable(const tls_session *s);

typedef struct tls_config {
    int server;
    u16 min_version, max_version;           /* 0: TLS 1.2 .. TLS 1.3 */
    const char *server_name;                /* client: SNI and the name the certificate must match */
    const char *alpn;                       /* comma list: client offers it, server picks from it */
    int verify;                             /* TLS_VERIFY_* */
    int no_host_check;                      /* verify the chain but not the name (Schannel SCH_CRED_NO_SERVERNAME_CHECK) */
    const x509_store *roots;
    u32 suites_off;                         /* bit per suite index (tls.c table) to leave out */
    int groups_off;                         /* bit 0 x25519, 1 secp256r1, 2 secp384r1 */
    /* server: our certificate chain (leaf first) and its private key */
    x509 *const *certs; int ncerts;
    const tls_privkey *key;                 /* (a client with a certificate, for servers that ask: the same two) */
    const u8 *ticket_key;                   /* server: 32 secret bytes that seal its tickets; NULL: no resumption */
    int client_cert;                        /* server: 1 ask the client for a certificate, 2 insist on one */
    /* client */
    const tls_session *resume;              /* must outlive the handshake; not used if it does not fit */
    void (*new_session)(void *ctx, tls_session *s);        /* a session to keep; it belongs to the callee now. NULL: tickets are ignored */
    void *cb_ctx;
    int want_ocsp;                          /* ask for a stapled OCSP response (tls_stapled_ocsp) */
} tls_config;

typedef struct tls_conn tls_conn;
tls_conn *tls_new(const tls_config *cfg);   /* cfg must outlive the connection */
void tls_conn_free(tls_conn *c);

int  tls_start(tls_conn *c);                /* client: queues the ClientHello */
int  tls_feed(tls_conn *c, const u8 *in, size_t len, size_t *used);   /* handshake records; stops after the last one */
const u8 *tls_output(tls_conn *c, size_t *len);    /* bytes waiting to go to the peer */
void tls_output_done(tls_conn *c, size_t n);
int  tls_handshake_done(const tls_conn *c);

/* application data */
int  tls_seal(tls_conn *c, const void *data, size_t len);            /* records into the output buffer */
int  tls_seal_parts(tls_conn *c, u8 *hdr, u8 *data, size_t len, u8 *trailer, size_t *trailer_len);   /* in place (SSPI) */
int  tls_open(tls_conn *c, u8 *buf, size_t len, size_t *used, u8 **plain, size_t *plen);   /* one record, in place */
int  tls_close_notify(tls_conn *c);                                  /* queues close_notify */
int  tls_key_update(tls_conn *c, int request);                       /* TLS 1.3 KeyUpdate (new write keys) */
size_t tls_header_size(const tls_conn *c), tls_trailer_size(const tls_conn *c);
#define TLS_MAX_PLAIN 16384

/* what was negotiated */
typedef struct {
    u16 version, suite, group, sigscheme;
    const char *suite_name, *group_name;
    int cipher_bits;                        /* 128 / 256 */
    int aead;                               /* 1 AES-GCM, 2 ChaCha20-Poly1305 */
    int hash;                               /* HASH_* of the PRF */
    int ems;                                /* TLS 1.2 extended master secret */
    int hrr;                                /* a HelloRetryRequest happened */
    int resumed;
    int cert_requested;                     /* client: the server asked for a certificate; 2: it got one */
    char alpn[32];
    char sni[256];                          /* server: what the client asked for */
} tls_info;
void tls_get_info(const tls_conn *c, tls_info *info);
int  tls_peer_certs(const tls_conn *c, x509 *const **certs);         /* the peer's chain as sent */
int  tls_stapled_ocsp(const tls_conn *c, const u8 **der, size_t *len);   /* 0: there is one (not checked yet) */
const x509_chain *tls_verify_result(const tls_conn *c);              /* after TLS_VERIFY_CHAIN */
int  tls_last_alert(const tls_conn *c, int *sent);                   /* last alert description (sent or received) */

/* exporters: RFC 5705 / RFC 8446 7.5 (for completeness; Schannel EAP users) */
int  tls_export_keying(tls_conn *c, const char *label, const u8 *ctx, size_t clen, u8 *out, size_t olen);

#endif
