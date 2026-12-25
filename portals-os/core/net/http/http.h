/*
 * http.h - the HTTP/1.1 client under WinHTTP, WinINet and urlmon (Portals'
 * own): URLs, plain or TLS connections (net/tls, certificate checks with
 * optional "ignore" flags), requests with headers and a body, status line and
 * headers, chunked transfer, Content-Length or read-to-close bodies,
 * redirects (301/302/303/307/308, relative Locations, method rules), and
 * Content-Encoding gzip/deflate decoding (inflate.c). HTTP/2 (http2.c) if
 * the program wants it and the server chooses it. Connections are used again
 * (conn.c: a pool for the process, TLS sessions, proxies, the server's
 * certificate and its revocation).
 *
 * The sockets come from netio.h: Winsock (ws2_32 in portals.dll) in Portals,
 * POSIX sockets in the host tests.
 */
#ifndef PORTALS_HTTP_H
#define PORTALS_HTTP_H
#include "../tls/tls.h"
#include "inflate.h"

/* ---- sockets (netio_win.c / the host tests) ---- */
typedef s64 netsock;
int  netio_connect(const char *host, u16 port, int timeout_ms, netsock *out, char *addr, size_t addrmax);   /* 0 or HTTP_E_* */
int  netio_send(netsock s, const void *p, int n);
int  netio_recv(netsock s, void *p, int n);          /* bytes, 0 = closed, < 0 error (HTTP_E_TIMEOUT...) */
void netio_set_timeouts(netsock s, int recv_ms, int send_ms);
void netio_close(netsock s);
int  netio_pending(netsock s);                       /* 1: data, or the end of the connection, can be read without waiting */
/* a lock and a condition in one; all zero is ready */
typedef struct { void *p[12]; } hsync;
void sync_lock(hsync *s);
void sync_unlock(hsync *s);
void sync_wait(hsync *s, int ms);                    /* gives the lock back until sync_wake (or the time is over) */
void sync_wake(hsync *s);                            /* all who wait */
u64  netio_ms(void);
const char *netio_env(const char *name);             /* an environment variable, or NULL */

enum {
    HTTP_E_RESOLVE = -1, HTTP_E_CONNECT = -2, HTTP_E_TIMEOUT = -3, HTTP_E_TLS = -4, HTTP_E_CERT = -5,
    HTTP_E_PROTOCOL = -6, HTTP_E_REDIRECTS = -7, HTTP_E_CLOSED = -8, HTTP_E_URL = -9, HTTP_E_NOMEM = -10,
    HTTP_E_DECODE = -11, HTTP_E_SEND = -12, HTTP_E_CANCELLED = -13,
    HTTP_E_AGAIN = -14                           /* inside: the server did not look at the request, a new connection may */
};
const char *http_error_name(int e);

typedef struct {
    char scheme[8];
    char host[256];
    u16 port;
    int secure, port_given;
    char *path;                                  /* path + query (allocated), "/" at least */
    char user[64], pass[64];
} http_url;
int  http_parse_url(const char *url, http_url *u);   /* 0 ok */
void http_url_free(http_url *u);

/* certificate errors a program may ignore (WinHTTP SECURITY_FLAG_IGNORE_* values) */
#define HTTP_IGNORE_UNKNOWN_CA   0x0100
#define HTTP_IGNORE_WRONG_USAGE  0x0200
#define HTTP_IGNORE_CN_INVALID   0x1000
#define HTTP_IGNORE_DATE_INVALID 0x2000

typedef struct {
    int max_redirects;                           /* 0: do not follow */
    int decompress;                              /* send Accept-Encoding: gzip, deflate and decode */
    u32 cert_ignore;                             /* HTTP_IGNORE_* */
    int connect_timeout, recv_timeout, send_timeout;   /* ms, 0 = default (60 s / 30 s) */
    const char *user_agent;
    int tls_min, tls_max;                        /* 0 = TLS 1.2 .. 1.3 */
    volatile int *cancel;                        /* set to 1 from another thread: stop */
    int http2;                                   /* 1: offer HTTP/2 (only over TLS) */
    int no_reuse;                                /* a connection of its own, closed afterwards */
    int check_revocation;                        /* ask the certificate's OCSP responder or CRL (a stapled answer is always looked at). An answer
                                                  * that does not come lets the certificate pass, as in browsers: revfetch.c */
    const char *proxy;                           /* "host:port", or per scheme "http=host:port;https=host:port"; NULL: straight */
    const char *proxy_bypass;                    /* "localhost;*.example.com;10.*;<local>" */
    const char *proxy_user, *proxy_pass;         /* Basic */
    x509 *const *client_certs; int n_client_certs; const tls_privkey *client_key;       /* for servers that ask */
} http_opts;
/* the proxy the environment names for this URL (HTTPS_PROXY, HTTP_PROXY, ALL_PROXY, NO_PROXY; also in small letters): "[user:pass@]host:port" -> 1 */
int  http_env_proxy(const http_url *u, char *out, size_t max);
int  http_bypass(const char *list, const char *host);
void http_pool_trim(void);                       /* close the connections that wait */


typedef struct http_req http_req;
http_req *http_req_new(const char *method, const char *url);   /* NULL if the URL is bad */
int  http_add_headers(http_req *r, const char *lines);   /* "Name: value\r\n..." (or one line without CRLF) */
int  http_execute(http_req *r, const void *body, size_t len, const http_opts *o);   /* 0 or HTTP_E_* */
int  http_status(const http_req *r);
const char *http_reason(const http_req *r);
const char *http_version(const http_req *r);     /* "HTTP/1.1" */
const char *http_raw_headers(const http_req *r); /* status line + headers, CRLF each, empty line at the end */
const char *http_header(const http_req *r, const char *name, int index);   /* value or NULL */
int  http_header_count(const http_req *r);
const char *http_header_at(const http_req *r, int i, const char **value);
s64  http_content_length(const http_req *r);     /* body bytes as sent (-1 unknown) */
int  http_read(http_req *r, void *buf, size_t n);   /* decoded body bytes, 0 at the end, < 0 HTTP_E_* */
int  http_available(http_req *r);                /* bytes readable without waiting (waits for the first ones) */
const char *http_url_string(const http_req *r);  /* after redirects: the final URL */
int  http_redirects(const http_req *r);
int  http_cert_error(const http_req *r);         /* X509_E_* of the last TLS connection */
int  http_tls_error(const http_req *r);          /* TLS_E_* */
const tls_info *http_tls_info(const http_req *r);   /* NULL on plain HTTP */
int  http_is_http2(const http_req *r);
int  http_reused(const http_req *r);             /* went over a connection that was there already */
int  http_client_cert_wanted(const http_req *r); /* the server asked for a certificate and we had none */
int  http_peer_cert_der(const http_req *r, int i, const u8 **der, size_t *len);        /* the i-th certificate the server sent, 0 its own */
void http_req_free(http_req *r);

/* trust anchors for HTTPS: set once (Portals: crypt32's Root store) */
extern const x509_store *(*http_roots)(void);

#endif
