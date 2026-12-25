/*
 * pkcs12.h - reads PKCS #12 files (.pfx, .p12; RFC 7292): certificates and
 * private keys under a password. Portals' own.
 */
#ifndef PORTALS_TLS_PKCS12_H
#define PORTALS_TLS_PKCS12_H
#include "x509.h"

enum { P12_OK = 0, P12_E_BAD = -1, P12_E_PASSWORD = -2, P12_E_UNSUPPORTED = -3, P12_E_NOMEM = -4 };
#define P12_MAX_KEYS 8
#define P12_MAX_CERTS 32
typedef struct { u8 id[32]; int idn; u16 name[100]; int namen; } p12_attr;       /* localKeyId, friendlyName (UTF-16) */
typedef struct {
    struct { u8 *der; size_t n; p12_attr a; } keys[P12_MAX_KEYS];                  /* PKCS #8, in the clear */
    struct { x509 *x; p12_attr a; } certs[P12_MAX_CERTS];
    int nkeys, ncerts;
} pkcs12;
/* the password in UTF-16, without a NUL. P12_*; on an error *o is empty */
int  pkcs12_parse(pkcs12 *o, const u8 *der, size_t len, const u16 *pw, size_t pwn);
void pkcs12_free(pkcs12 *o);                     /* wipes the keys */
/* 1: k is the private key of c */
int  privkey_matches(const tls_privkey *k, const x509 *c);
#endif
