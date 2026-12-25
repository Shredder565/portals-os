/* keys.h - private keys kept for their user (keys.c). Our own. */
#ifndef PORTALS_KEYS_H
#define PORTALS_KEYS_H
#include "w32int.h"
#define KEY_NAME_MAX 48
/* keeps a PKCS #8 key; name: what to ask for it with later. The same key (its certificate's public key) gets the same name */
int  key_store(const u8 *pkcs8, size_t n, const x509 *cert, wchar name[KEY_NAME_MAX]);
tls_privkey *key_load(const wchar *name);        /* to be freed; NULL: not there, or not this user's */
int  key_delete(const wchar *name);
u64  key_handle(tls_privkey *k);                 /* an NCRYPT_KEY_HANDLE that owns k */
#endif
