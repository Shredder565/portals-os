/* webopts.h - what WinHTTP, WinINet and urlmon have in common above net/http: which proxy, passwords, client certificates. Our own. */
#ifndef PORTALS_WEBOPTS_H
#define PORTALS_WEBOPTS_H
#include "../../crypt32/user/w32int.h"
#include "../../../net/http/http.h"

enum { WP_DEFAULT, WP_NONE, WP_NAMED };          /* the settings of the user, else the environment; straight; the program's own */
typedef struct {
    int mode;
    char *proxy, *bypass;                        /* WP_NAMED */
    char *puser, *ppass;                         /* for the proxy */
    char *user, *pass;                           /* for the server: Basic */
    const void *cert;                            /* a client certificate (PCCERT_CONTEXT, a reference of its own) */
} web_cfg;
int  web_cfg_copy(web_cfg *to, const web_cfg *from);
void web_cfg_free(web_cfg *c);
void web_set(char **where, char *value);         /* takes value; the old one is wiped and freed */

/* fills the proxy, client certificate and revocation fields of o for one request; web_end frees what it needed for that */
typedef struct { char env[300], *proxy, *bypass, *user, *pass; x509 *certs[X509_MAX_CHAIN]; int ncerts; tls_privkey *key; } web_req;
void web_begin(web_req *w, const web_cfg *c, const char *url, http_opts *o);
void web_end(web_req *w);
/* "Authorization: Basic ..." into the request, if there is a user name */
void web_auth(http_req *r, const web_cfg *c);
int  web_auth_schemes(const http_req *r, u32 *supported, u32 *first, u32 *target);       /* WINHTTP_AUTH_*; 0: no 401 or 407 */
/* HKCU\Software\Microsoft\Windows\CurrentVersion\Internet Settings; 1: a proxy is on */
int  web_user_proxy(char **proxy, char **bypass);
u32  web_user_setting(const char *name, u32 dflt);
#endif
