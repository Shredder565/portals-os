/* conn.h - connections of http.c: opened (straight or through a proxy, TLS, the server's certificate checked), kept for the next
 * request, shared by the streams of HTTP/2. Internal to core/net/http. */
#ifndef PORTALS_HTTP_CONN_H
#define PORTALS_HTTP_CONN_H
#include "http2.h"
typedef struct hconn hconn;
struct hconn {
    netsock s;
    int open, secure, proxied;                   /* proxied: an HTTP proxy that wants whole URLs */
    tls_conn *t;
    tls_config cfg;
    char host[256], addr[64];
    char *key;                                   /* what a request must have in common with it */
    u8 *raw; size_t raw_n;                       /* received, not yet decrypted */
    u8 plain[TLS_MAX_PLAIN]; size_t p_off, p_n;
    int eof, tls_err, cert_err;
    tls_info info; int have_info;
    u8 *certs; size_t certs_n;                   /* what the server sent, one behind the other */
    hsync io;                                    /* the TLS state: sealing and opening records */
    h2conn *h2;
    int refs;                                    /* requests on it (HTTP/2: many); 0: it waits */
    u64 idle_since;
    tls_session *resume;
    hconn *next;                                 /* the pool */
};
/* a connection for this request: from the pool, or a new one (fresh: always). HTTP_E_*, or HTTP_PROXY_SAYS: the proxy's answer to CONNECT was
 * not 200 and is to be read from *c like a response */
#define HTTP_PROXY_SAYS 1
int  conn_get(const http_url *u, const http_opts *o, int fresh, hconn **c, int *reused);
void conn_put(hconn *c, int again);              /* the request is over; again: the connection can take another one */
int  conn_write(hconn *c, const void *p, size_t n);
int  conn_read(hconn *c, u8 *buf, size_t n);     /* plaintext: > 0 bytes, 0 at the end, < 0 error */
int  proxy_header(const http_opts *o, char *out, size_t max);        /* "Proxy-Authorization: ...\r\n", or empty */
/* revfetch.c: REV_* of a certificate, asked for over the network (answers are kept) */
int  rev_lookup(const x509 *c, const x509 *issuer, int timeout_ms, rev_info *i);
#endif
