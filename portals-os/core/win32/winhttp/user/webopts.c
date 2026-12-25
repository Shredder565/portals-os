/*
 * webopts.c - proxies, passwords and client certificates of WinHTTP, WinINet
 * and urlmon (see webopts.h).
 *
 * Which proxy, for a program that asks for the default:
 *   1. ProxyEnable / ProxyServer / ProxyOverride in the user's Internet
 *      Settings (what "Proxy" in Windows' settings writes)
 *   2. HTTPS_PROXY, http_proxy, ALL_PROXY and NO_PROXY of the environment, for
 *      ported programs and for people who set them for everything else
 * A script (AutoConfigURL, WPAD) is not run: there is no JavaScript here.
 */
#include "webopts.h"

static const char is_key[] = "Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";

void web_set(char **where, char *v)
{
    if (*where) tls_wipe(*where, strlen(*where));
    proc_free(*where);
    *where = v;
}
static char *dup0(const char *s) { return s ? str_dup(s) : NULL; }
int web_cfg_copy(web_cfg *t, const web_cfg *f)
{
    t->mode = f->mode;
    t->proxy = dup0(f->proxy); t->bypass = dup0(f->bypass); t->puser = dup0(f->puser); t->ppass = dup0(f->ppass);
    t->user = dup0(f->user); t->pass = dup0(f->pass);
    t->cert = f->cert ? crypt32_ctx_dup(f->cert) : NULL;
    return 0;
}
void web_cfg_free(web_cfg *c)
{
    char **p[] = { &c->proxy, &c->bypass, &c->puser, &c->ppass, &c->user, &c->pass };
    for (int i = 0; i < 6; i++) web_set(p[i], NULL);
    if (c->cert) crypt32_ctx_free(c->cert);
    c->cert = NULL;
}

static HANDLE open_settings(void)
{
    wchar k[80];
    HANDLE h;
    for (size_t i = 0; i < sizeof is_key; i++) k[i] = (u8)is_key[i];
    return imp_RegOpenKeyExW()(HKEY_CURRENT_USER, k, 0, KEY_READ, &h) ? NULL : h;
}
static char *read_text(HANDLE h, const char *name)
{
    wchar n[40], v[1024];
    u32 type, len = sizeof v - 2, i = 0;
    for (; name[i] && i < 39; i++) n[i] = (u8)name[i];
    n[i] = 0;
    if (imp_RegQueryValueExW()(h, n, NULL, &type, v, &len) || type != REG_SZ) return NULL;
    v[len / 2] = 0;
    return *v ? w_to_utf8(v, (size_t)-1) : NULL;
}
static u32 read_number(HANDLE h, const char *name, u32 dflt)
{
    wchar n[40];
    u32 type, len = 4, v = 0, i = 0;
    for (; name[i] && i < 39; i++) n[i] = (u8)name[i];
    n[i] = 0;
    return !imp_RegQueryValueExW()(h, n, NULL, &type, &v, &len) && type == REG_DWORD ? v : dflt;
}
u32 web_user_setting(const char *name, u32 dflt)
{
    HANDLE h = open_settings();
    u32 v = h ? read_number(h, name, dflt) : dflt;
    if (h) imp_RegCloseKey()(h);
    return v;
}
int web_user_proxy(char **proxy, char **bypass)
{
    HANDLE h = open_settings();
    *proxy = *bypass = NULL;
    if (!h) return 0;
    if (read_number(h, "ProxyEnable", 0)) { *proxy = read_text(h, "ProxyServer"); *bypass = *proxy ? read_text(h, "ProxyOverride") : NULL; }
    imp_RegCloseKey()(h);
    return *proxy != NULL;
}

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static void unescape(char *s)
{
    char *o = s;
    for (; *s; s++) {
        int a = s[0] == '%' ? hexv(s[1]) : -1, b = a >= 0 ? hexv(s[2]) : -1;
        if (b >= 0 && (a | b)) { *o++ = (char)(a << 4 | b); s += 2; } else *o++ = *s;
    }
    *o = 0;
}

void web_begin(web_req *w, const web_cfg *c, const char *url, http_opts *o)
{
    memset(w, 0, sizeof *w);
    o->proxy_user = c->puser; o->proxy_pass = c->ppass;
    http_url u;
    if (c->mode == WP_NAMED) { o->proxy = c->proxy; o->proxy_bypass = c->bypass; }
    else if (c->mode == WP_DEFAULT && web_user_proxy(&w->proxy, &w->bypass)) { o->proxy = w->proxy; o->proxy_bypass = w->bypass; }
    else if (c->mode == WP_DEFAULT && !http_parse_url(url, &u)) {
        if (http_env_proxy(&u, w->env, sizeof w->env)) {
            char *at = NULL;                     /* user:password@host:port */
            for (char *p = w->env; *p; p++) if (*p == '@') at = p;
            o->proxy = at ? at + 1 : w->env;
            if (at && !c->puser) {
                *at = 0;
                char *colon = strchr(w->env, ':');
                if (colon) *colon = 0;
                unescape(w->env);
                if (colon) unescape(colon + 1);
                o->proxy_user = w->env; o->proxy_pass = colon ? colon + 1 : "";
            }
            o->proxy_bypass = netio_env("NO_PROXY");
            if (!o->proxy_bypass) o->proxy_bypass = netio_env("no_proxy");
        }
        http_url_free(&u);
    }
    if (c->cert && (w->key = crypt32_ctx_key(c->cert)) != NULL) {
        w->ncerts = crypt32_ctx_chain(c->cert, w->certs, X509_MAX_CHAIN);
        o->client_certs = w->certs; o->n_client_certs = w->ncerts; o->client_key = w->key;
    }
}
void web_end(web_req *w)
{
    proc_free(w->proxy); proc_free(w->bypass);
    tls_wipe(w->env, sizeof w->env);
    for (int i = 0; i < w->ncerts; i++) x509_delete(w->certs[i]);
    if (w->key) { privkey_free(w->key); proc_free(w->key); }
    memset(w, 0, sizeof *w);
}

void web_auth(http_req *r, const web_cfg *c)
{
    if (!c->user) return;
    size_t un = strlen(c->user), pn = c->pass ? strlen(c->pass) : 0, n = un + pn + 1;
    char *t = proc_alloc(n + 1), *b = proc_alloc(n * 2 + 64);
    if (t && b) {
        memcpy(t, c->user, un); t[un] = ':';
        if (pn) memcpy(t + un + 1, c->pass, pn);
        memcpy(b, "Authorization: Basic ", 21);
        if (base64_encode((u8 *)t, n, b + 21, n * 2 + 40, 0) > 0) http_add_headers(r, b);
        tls_wipe(t, n); tls_wipe(b, n * 2 + 64);
    }
    proc_free(t); proc_free(b);
}

int web_auth_schemes(const http_req *r, u32 *supported, u32 *first, u32 *target)
{
    static const struct { const char *name; u32 bit; } sch[] = { { "Basic", 1 }, { "NTLM", 2 }, { "Digest", 8 }, { "Negotiate", 16 } };
    int st = r ? http_status(r) : 0;
    const char *h;
    *supported = *first = 0;
    if (st != 401 && st != 407) return 0;
    *target = st == 407;
    for (int i = 0; (h = http_header(r, st == 407 ? "Proxy-Authenticate" : "WWW-Authenticate", i)) != NULL; i++)
        for (size_t k = 0; k < sizeof sch / sizeof *sch; k++) {
            size_t l = strlen(sch[k].name), j = 0;
            while (j < l && tolower_((u8)h[j]) == tolower_((u8)sch[k].name[j])) j++;
            if (j == l && (!h[l] || h[l] == ' ' || h[l] == ',')) { *supported |= sch[k].bit; if (!*first) *first = sch[k].bit; }
        }
    return *supported != 0;
}
