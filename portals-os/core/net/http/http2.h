/*
 * http2.h - an HTTP/2 client (RFC 9113) with HPACK (RFC 7541), over a transport it gets as callbacks (conn.c: a TLS
 * connection that chose "h2"). Several threads can have requests under way on one connection: whoever waits first reads
 * for all. Flow control both ways; no server push (refused), no priorities, no HTTP/2 without TLS.
 */
#ifndef PORTALS_HTTP2_H
#define PORTALS_HTTP2_H
#include "http.h"
#ifdef PORTALS_USER_BUILD
void *memchr(const void *s, int c, size_t n);     /* netio_win.c */
#endif
typedef struct {
    void *ctx;
    int (*send)(void *ctx, const void *p, size_t n);                 /* all of it: 0, or HTTP_E_* */
    int (*recv)(void *ctx, u8 *p, size_t n);                         /* waits: bytes, 0 closed, HTTP_E_* */
    int (*pending)(void *ctx);                                       /* something can be read without waiting */
} h2_io;
typedef struct h2conn h2conn;
typedef struct h2stream h2stream;
h2conn *h2_open(const h2_io *io);                                    /* sends the preface; NULL: no memory */
void h2_free(h2conn *h);                                             /* (no stream may be left) */
int  h2_usable(h2conn *h);                                           /* 1: another request fits */
int  h2_request(h2conn *h, const char *method, const char *scheme, const char *authority, const char *path, const char *lines, int body, h2stream **s);
int  h2_body(h2stream *s, const void *p, size_t n, int last);
int  h2_head(h2stream *s, char **raw);                               /* waits for the answer: "HTTP/2.0 200\r\nname: value\r\n...\r\n", to be freed */
int  h2_read(h2stream *s, u8 *p, int max);                           /* body bytes, 0 at the end, HTTP_E_* */
void h2_end(h2stream *s);                                            /* done with it (cancelled if it is not finished) */

/* HPACK, for the tests */
typedef struct { struct { char *name, *value; size_t size; } e[128]; int n, at; size_t size, max, limit; } hpack_table;      /* a ring, the newest at `at` */
void hpack_init(hpack_table *t);
void hpack_free(hpack_table *t);
/* calls back for each field; 0, or -1: the block is bad (the connection must end) */
int  hpack_decode(hpack_table *t, const u8 *p, size_t n, int (*field)(void *ctx, const char *name, size_t nn, const char *value, size_t vn), void *ctx);
int  hpack_huffman(const u8 *p, size_t n, char *out, size_t max);
#endif
