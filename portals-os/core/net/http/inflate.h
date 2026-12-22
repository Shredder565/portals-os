/*
 * inflate.h - DEFLATE decompression (RFC 1951) with the zlib (RFC 1950) and
 * gzip (RFC 1952) wrappers, streaming: compressed bytes are pulled from a
 * callback when needed, decompressed bytes are read in any amounts. Written
 * for Portals (WinHTTP/WinINet/urlmon Content-Encoding: gzip, deflate).
 */
#ifndef PORTALS_INFLATE_H
#define PORTALS_INFLATE_H
#include "../tls/port.h"

enum { ZW_RAW, ZW_ZLIB, ZW_GZIP, ZW_AUTO_DEFLATE };   /* AUTO_DEFLATE: zlib if the header says so, else raw (HTTP "deflate") */
#define INFLATE_E_DATA  (-1)      /* corrupt stream (bad code, distance too far, checksum) */
#define INFLATE_E_EOF   (-2)      /* the input ended early */
#define INFLATE_E_NOMEM (-3)

typedef int (*inflate_pull_fn)(void *ctx, u8 *buf, int max);   /* > 0 bytes, 0 end, < 0 error */
typedef struct inflater inflater;
inflater *inflate_new(int wrapper, inflate_pull_fn pull, void *ctx);
int  inflate_read(inflater *z, u8 *out, int max);   /* bytes (> 0), 0 at the end of the stream, or INFLATE_E_* */
void inflate_free(inflater *z);
u32  crc32_update(u32 crc, const u8 *p, size_t n);  /* zlib.crc32 */

#endif
