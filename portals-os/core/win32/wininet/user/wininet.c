/*
 * wininet.c - wininet.dll basics for programs (part of portals.dll), on the
 * same HTTP/1.1, HTTP/2 and TLS client as WinHTTP (net/http):
 *
 *   InternetOpenA/W, InternetConnectA/W, HttpOpenRequestA/W, HttpAddRequestHeadersA/W,
 *   HttpSendRequestA/W, HttpQueryInfoA/W (status, raw headers, any header, CUSTOM with
 *   the name in the buffer, HTTP_QUERY_FLAG_NUMBER, request headers), InternetReadFile,
 *   InternetQueryDataAvailable, InternetOpenUrlA/W (http/https: request + response in
 *   one call), InternetCloseHandle, InternetSetOptionA/W / InternetQueryOptionA/W
 *   (security flags, timeouts, HTTP decoding, URL, context), InternetCrackUrlA/W,
 *   InternetGetConnectedState, InternetCheckConnectionA/W, InternetAttemptConnect,
 *   InternetSetStatusCallback (stored; synchronous use only), InternetGetLastResponseInfo.
 *
 * Proxies as in WinHTTP (win32/winhttp/user/webopts.c): the user's settings, the
 * environment, or the program's own, with Basic; no scripts. Revocation is
 * checked unless the user's CertificateRevocation setting is 0. HTTP/2 with
 * INTERNET_OPTION_ENABLE_HTTP_PROTOCOL.
 *
 * Synchronous only (INTERNET_FLAG_ASYNC is ignored: calls complete before they
 * return). No cache, no cookies, no FTP. Certificate errors come back as
 * ERROR_INTERNET_INVALID_CA, ..._SEC_CERT_CN_INVALID, ..._SEC_CERT_DATE_INVALID.
 */
#include "../../crypt32/user/w32int.h"
#include "../../winhttp/user/webopts.h"

#define ERROR_INTERNET_TIMEOUT 12002
#define ERROR_INTERNET_INTERNAL_ERROR 12004
#define ERROR_INTERNET_INVALID_URL 12005
#define ERROR_INTERNET_UNRECOGNIZED_SCHEME 12006
#define ERROR_INTERNET_NAME_NOT_RESOLVED 12007
#define ERROR_INTERNET_INVALID_OPTION 12009
#define ERROR_INTERNET_INCORRECT_HANDLE_TYPE 12018
#define ERROR_INTERNET_CANNOT_CONNECT 12029
#define ERROR_INTERNET_CONNECTION_ABORTED 12030
#define ERROR_INTERNET_SEC_CERT_DATE_INVALID 12037
#define ERROR_INTERNET_SEC_CERT_CN_INVALID 12038
#define ERROR_INTERNET_INVALID_CA 12045
#define ERROR_HTTP_HEADER_NOT_FOUND 12150
#define ERROR_HTTP_INVALID_SERVER_RESPONSE 12152
#define ERROR_HTTP_REDIRECT_FAILED 12156
#define ERROR_INTERNET_SECURITY_CHANNEL_ERROR 12157
#define ERROR_INTERNET_SEC_INVALID_CERT 12169
#define ERROR_INTERNET_SEC_CERT_REVOKED 12170
#define ERROR_INTERNET_CLIENT_AUTH_CERT_NEEDED 12044
#define ERROR_INTERNET_OPERATION_CANCELLED 12017

#define INTERNET_FLAG_RELOAD 0x80000000
#define INTERNET_FLAG_SECURE 0x00800000
#define INTERNET_FLAG_NO_AUTO_REDIRECT 0x00200000
#define INTERNET_FLAG_IGNORE_CERT_CN_INVALID 0x00001000
#define INTERNET_FLAG_IGNORE_CERT_DATE_INVALID 0x00002000
#define INTERNET_SERVICE_HTTP 3

enum { I_SESSION = 1, I_CONNECT, I_REQUEST };
#define IH_MAGIC 0x494E4554u
typedef struct ihandle {
    u32 magic;
    int type;
    struct ihandle *parent;
    volatile int refs;
    char *agent, *host, *verb, *path, *headers;
    u16 port;
    u32 flags, sec_flags, sec_all;               /* sec_all: with the flags that are not HTTP_IGNORE_* */
    int connect_to, send_to, recv_to, decoding;
    u64 context;
    void *callback;
    http_req *req;
    int sent, http2;
    web_cfg web;
} ihandle;

static ihandle *get(void *h, int type)
{
    ihandle *w = h;
    if (!w || w->magic != IH_MAGIC) { w32_set_error(ERROR_INVALID_HANDLE); return NULL; }
    if (type && w->type != type) { w32_set_error(ERROR_INTERNET_INCORRECT_HANDLE_TYPE); return NULL; }
    return w;
}

static ihandle *new_handle(int type, ihandle *parent)
{
    ihandle *w = proc_alloc(sizeof *w);
    if (!w) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    memset(w, 0, sizeof *w);
    w->magic = IH_MAGIC; w->type = type; w->parent = parent; w->refs = 1;
    w->connect_to = 60000; w->send_to = 30000; w->recv_to = 30000;
    if (parent) {
        __atomic_add_fetch(&parent->refs, 1, __ATOMIC_SEQ_CST);
        w->agent = parent->agent ? str_dup(parent->agent) : NULL;
        w->host = parent->host ? str_dup(parent->host) : NULL;
        w->port = parent->port; w->sec_flags = parent->sec_flags; w->sec_all = parent->sec_all; w->decoding = parent->decoding;
        w->connect_to = parent->connect_to; w->send_to = parent->send_to; w->recv_to = parent->recv_to;
        w->callback = parent->callback; w->http2 = parent->http2;
        web_cfg_copy(&w->web, &parent->web);
    }
    return w;
}

static void release(ihandle *w)
{
    while (w && __atomic_sub_fetch(&w->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        ihandle *p = w->parent;
        http_req_free(w->req);
        if (w->type == I_SESSION) http_pool_trim();
        web_cfg_free(&w->web);
        proc_free(w->agent); proc_free(w->host); proc_free(w->verb); proc_free(w->path); proc_free(w->headers);
        w->magic = 0;
        proc_free(w);
        w = p;
    }
}

static u32 map_error(ihandle *w, int e)
{
    int ce = w->req ? http_cert_error(w->req) : 0;
    switch (e) {
    case HTTP_E_RESOLVE: return ERROR_INTERNET_NAME_NOT_RESOLVED;
    case HTTP_E_CONNECT: return ERROR_INTERNET_CANNOT_CONNECT;
    case HTTP_E_TIMEOUT: return ERROR_INTERNET_TIMEOUT;
    case HTTP_E_CERT:
        return ce == X509_E_UNTRUSTED || ce == X509_E_PARTIAL ? ERROR_INTERNET_INVALID_CA : ce == X509_E_HOSTNAME ? ERROR_INTERNET_SEC_CERT_CN_INVALID :
               ce == X509_E_EXPIRED ? ERROR_INTERNET_SEC_CERT_DATE_INVALID : ce == X509_E_REVOKED ? ERROR_INTERNET_SEC_CERT_REVOKED : ERROR_INTERNET_SEC_INVALID_CERT;
    case HTTP_E_TLS: return w->req && http_client_cert_wanted(w->req) ? ERROR_INTERNET_CLIENT_AUTH_CERT_NEEDED : ERROR_INTERNET_SECURITY_CHANNEL_ERROR;
    case HTTP_E_PROTOCOL: case HTTP_E_DECODE: return ERROR_HTTP_INVALID_SERVER_RESPONSE;
    case HTTP_E_REDIRECTS: return ERROR_HTTP_REDIRECT_FAILED;
    case HTTP_E_URL: return ERROR_INTERNET_INVALID_URL;
    case HTTP_E_NOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    }
    return ERROR_INTERNET_CONNECTION_ABORTED;
}

/* INTERNET_OPEN_TYPE: 0 the user's settings, 1 none, 3 this proxy, 4 the user's without a script. Takes the texts. */
static void set_proxy(ihandle *w, u32 access, char *proxy, char *bypass)
{
    w->web.mode = access == 1 ? WP_NONE : access == 3 && proxy ? WP_NAMED : WP_DEFAULT;
    web_set(&w->web.proxy, proxy); web_set(&w->web.bypass, bypass);
}

static void *open_session(char *agent, u32 flags, u32 access, char *proxy, char *bypass)
{
    if (!http_roots) http_roots = crypt32_roots;
    ihandle *w = new_handle(I_SESSION, NULL);
    if (!w) { proc_free(agent); proc_free(proxy); proc_free(bypass); return NULL; }
    set_proxy(w, access, proxy, bypass);
    w->agent = agent;
    w->flags = flags;
    return w;
}
static void *WINAPI InternetOpenW(const wchar *agent, u32 access, const wchar *proxy, const wchar *bypass, u32 flags)
{
    return open_session(agent ? w_to_utf8(agent, (size_t)-1) : NULL, flags, access, proxy ? w_to_utf8(proxy, (size_t)-1) : NULL, bypass ? w_to_utf8(bypass, (size_t)-1) : NULL);
}
static void *WINAPI InternetOpenA(const char *agent, u32 access, const char *proxy, const char *bypass, u32 flags)
{
    return open_session(agent ? str_dup(agent) : NULL, flags, access, proxy ? str_dup(proxy) : NULL, bypass ? str_dup(bypass) : NULL);
}

static void *connect_(void *hs, char *server, u16 port, char *user, char *pass, u32 service, u32 flags, u64 ctx)
{
    ihandle *s = get(hs, I_SESSION);
    if (!s || !server) { proc_free(server); proc_free(user); proc_free(pass); return NULL; }
    if (service != INTERNET_SERVICE_HTTP) { proc_free(server); proc_free(user); proc_free(pass); w32_set_error(ERROR_NOT_SUPPORTED); return NULL; }
    ihandle *c = new_handle(I_CONNECT, s);
    if (!c) { proc_free(server); proc_free(user); proc_free(pass); return NULL; }
    if (user && *user) { web_set(&c->web.user, user); web_set(&c->web.pass, pass); } else { proc_free(user); proc_free(pass); }
    c->host = server; c->port = port; c->flags = flags; c->context = ctx;
    return c;
}
static void *WINAPI InternetConnectW(void *hs, const wchar *server, u16 port, const wchar *user, const wchar *pass, u32 service, u32 flags, uptr ctx)
{
    return connect_(hs, server ? w_to_utf8(server, (size_t)-1) : NULL, port, user ? w_to_utf8(user, (size_t)-1) : NULL, pass ? w_to_utf8(pass, (size_t)-1) : NULL, service, flags, ctx);
}
static void *WINAPI InternetConnectA(void *hs, const char *server, u16 port, const char *user, const char *pass, u32 service, u32 flags, uptr ctx)
{
    return connect_(hs, server ? str_dup(server) : NULL, port, user ? str_dup(user) : NULL, pass ? str_dup(pass) : NULL, service, flags, ctx);
}

static void append_headers(ihandle *r, const char *h, size_t n)
{
    if (!h || !n) return;
    size_t old = r->headers ? strlen(r->headers) : 0;
    char *x = proc_realloc(r->headers, old + n + 3);
    if (!x) return;
    memcpy(x + old, h, n);
    size_t t = old + n;
    while (t > old && (x[t - 1] == '\r' || x[t - 1] == '\n' || !x[t - 1])) t--;
    if (t > old) { x[t++] = '\r'; x[t++] = '\n'; }
    x[t] = 0;
    r->headers = x;
}

static void *open_request(void *hc, char *verb, char *obj, u32 flags, u64 ctx)
{
    ihandle *c = get(hc, I_CONNECT);
    if (!c) { proc_free(verb); proc_free(obj); return NULL; }
    ihandle *r = new_handle(I_REQUEST, c);
    if (!r) { proc_free(verb); proc_free(obj); return NULL; }
    r->verb = verb && *verb ? verb : (proc_free(verb), str_dup("GET"));
    r->path = obj && *obj ? obj : (proc_free(obj), str_dup("/"));
    r->flags = flags | c->flags;
    r->context = ctx;
    if (flags & INTERNET_FLAG_IGNORE_CERT_CN_INVALID) r->sec_flags |= HTTP_IGNORE_CN_INVALID;
    if (flags & INTERNET_FLAG_IGNORE_CERT_DATE_INVALID) r->sec_flags |= HTTP_IGNORE_DATE_INVALID;
    return r;
}
static void *WINAPI HttpOpenRequestW(void *hc, const wchar *verb, const wchar *obj, const wchar *ver, const wchar *ref, const wchar **acc, u32 flags, uptr ctx)
{
    (void)ver; (void)ref; (void)acc;
    return open_request(hc, verb ? w_to_utf8(verb, (size_t)-1) : NULL, obj ? w_to_utf8(obj, (size_t)-1) : NULL, flags, ctx);
}
static void *WINAPI HttpOpenRequestA(void *hc, const char *verb, const char *obj, const char *ver, const char *ref, const char **acc, u32 flags, uptr ctx)
{
    (void)ver; (void)ref; (void)acc;
    return open_request(hc, verb ? str_dup(verb) : NULL, obj ? str_dup(obj) : NULL, flags, ctx);
}

static BOOL WINAPI HttpAddRequestHeadersW(void *h, const wchar *hd, u32 len, u32 mods)
{
    (void)mods;
    ihandle *r = get(h, I_REQUEST);
    if (!r) return FALSE;
    char *a = w_to_utf8(hd, len == 0xFFFFFFFF || !len ? (size_t)-1 : len);
    append_headers(r, a, a ? strlen(a) : 0);
    proc_free(a);
    return TRUE;
}
static BOOL WINAPI HttpAddRequestHeadersA(void *h, const char *hd, u32 len, u32 mods)
{
    (void)mods;
    ihandle *r = get(h, I_REQUEST);
    if (!r) return FALSE;
    append_headers(r, hd, hd ? (len == 0xFFFFFFFF || !len ? strlen(hd) : len) : 0);
    return TRUE;
}

static BOOL send_request(ihandle *r, const void *body, u32 blen)
{
    int secure = (r->flags & INTERNET_FLAG_SECURE) != 0;
    u16 port = r->port ? r->port : (u16)(secure ? 443 : 80);
    char head[400];
    int v6 = strchr(r->host, ':') != NULL;
    fmt_snprintf(head, sizeof head, "%s://%s%s%s:%u", secure ? "https" : "http", v6 ? "[" : "", r->host, v6 ? "]" : "", port);
    size_t hl = strlen(head), pl = strlen(r->path);
    char *url = proc_alloc(hl + pl + 2);
    memcpy(url, head, hl);
    if (r->path[0] != '/') url[hl++] = '/';
    memcpy(url + hl, r->path, pl + 1);
    http_req_free(r->req);
    r->req = http_req_new(r->verb, url);
    if (!r->req) { proc_free(url); w32_set_error(ERROR_INTERNET_INVALID_URL); return FALSE; }
    if (r->headers) http_add_headers(r->req, r->headers);
    http_opts o;
    memset(&o, 0, sizeof o);
    o.max_redirects = r->flags & INTERNET_FLAG_NO_AUTO_REDIRECT ? 0 : 10;
    o.decompress = r->decoding;
    o.cert_ignore = r->sec_flags;
    o.connect_timeout = r->connect_to; o.recv_timeout = r->recv_to; o.send_timeout = r->send_to;
    o.user_agent = r->agent;
    o.http2 = r->http2;
    o.check_revocation = !(r->sec_all & 0x80) && web_user_setting("CertificateRevocation", 1);         /* SECURITY_FLAG_IGNORE_REVOCATION */
    web_req wr;
    web_begin(&wr, &r->web, url, &o);
    proc_free(url);
    web_auth(r->req, &r->web);
    int e = http_execute(r->req, body, blen, &o);
    web_end(&wr);
    if (e) {
        u32 we = map_error(r, e);
        if (e == HTTP_E_CERT) {
            char m[200];
            fmt_snprintf(m, sizeof m, "[wininet] %s: server certificate refused: %s\n", r->host, x509_error_names[http_cert_error(r->req)]);
            sys_debug(m);
        }
        w32_set_error(we);
        return FALSE;
    }
    r->sent = 1;
    return TRUE;
}
static BOOL WINAPI HttpSendRequestW(void *h, const wchar *hd, u32 hlen, void *opt, u32 olen)
{
    ihandle *r = get(h, I_REQUEST);
    if (!r) return FALSE;
    if (hd) { char *a = w_to_utf8(hd, hlen == 0xFFFFFFFF || !hlen ? (size_t)-1 : hlen); append_headers(r, a, a ? strlen(a) : 0); proc_free(a); }
    return send_request(r, opt, olen);
}
static BOOL WINAPI HttpSendRequestA(void *h, const char *hd, u32 hlen, void *opt, u32 olen)
{
    ihandle *r = get(h, I_REQUEST);
    if (!r) return FALSE;
    if (hd) append_headers(r, hd, hlen == 0xFFFFFFFF || !hlen ? strlen(hd) : hlen);
    return send_request(r, opt, olen);
}

static BOOL WINAPI InternetReadFile(void *h, void *buf, u32 len, u32 *got)
{
    ihandle *r = get(h, I_REQUEST);
    if (got) *got = 0;
    if (!r) return FALSE;
    if (!r->sent) { w32_set_error(ERROR_INTERNET_INCORRECT_HANDLE_TYPE); return FALSE; }
    u32 total = 0;
    while (total < len) {
        int n = http_read(r->req, (u8 *)buf + total, len - total);
        if (n < 0) { w32_set_error(map_error(r, n)); return FALSE; }
        if (n == 0) break;
        total += (u32)n;
    }
    if (got) *got = total;
    return TRUE;
}

static BOOL WINAPI InternetQueryDataAvailable(void *h, u32 *avail, u32 flags, uptr ctx)
{
    (void)flags; (void)ctx;
    ihandle *r = get(h, I_REQUEST);
    if (!r || !r->sent) return FALSE;
    int n = http_available(r->req);
    if (n < 0) { w32_set_error(map_error(r, n)); return FALSE; }
    if (avail) *avail = (u32)n;
    return TRUE;
}

static BOOL WINAPI InternetCloseHandle(void *h)
{
    ihandle *w = get(h, 0);
    if (!w) return FALSE;
    release(w);
    return TRUE;
}

/* ---- InternetOpenUrl: connect + request + send, one handle ---- */
static void *open_url(void *hs, char *url, char *hdrs, u32 flags, u64 ctx)
{
    ihandle *s = get(hs, I_SESSION);
    if (!s || !url) { proc_free(url); proc_free(hdrs); return NULL; }
    http_url u;
    if (http_parse_url(url, &u)) { proc_free(url); proc_free(hdrs); w32_set_error(ERROR_INTERNET_UNRECOGNIZED_SCHEME); return NULL; }
    ihandle *c = new_handle(I_CONNECT, s);
    if (!c) { http_url_free(&u); proc_free(url); proc_free(hdrs); return NULL; }
    c->host = str_dup(u.host); c->port = u.port;
    ihandle *r = open_request(c, str_dup("GET"), str_dup(u.path), flags | (u.secure ? INTERNET_FLAG_SECURE : 0), ctx);
    release(c);                                  /* the request keeps it */
    http_url_free(&u);
    proc_free(url);
    if (!r) { proc_free(hdrs); return NULL; }
    if (hdrs) { append_headers(r, hdrs, strlen(hdrs)); proc_free(hdrs); }
    if (!send_request(r, NULL, 0)) { u32 e = w32_get_error(); release(r); w32_set_error(e); return NULL; }
    return r;
}
static void *WINAPI InternetOpenUrlW(void *hs, const wchar *url, const wchar *hd, u32 hlen, u32 flags, uptr ctx)
{
    return open_url(hs, url ? w_to_utf8(url, (size_t)-1) : NULL, hd ? w_to_utf8(hd, hlen == 0xFFFFFFFF || !hlen ? (size_t)-1 : hlen) : NULL, flags, ctx);
}
static void *WINAPI InternetOpenUrlA(void *hs, const char *url, const char *hd, u32 hlen, u32 flags, uptr ctx)
{
    char *h = NULL;
    if (hd) { size_t n = hlen == 0xFFFFFFFF || !hlen ? strlen(hd) : hlen; h = proc_alloc(n + 1); memcpy(h, hd, n); h[n] = 0; }
    return open_url(hs, url ? str_dup(url) : NULL, h, flags, ctx);
}

/* ---- HttpQueryInfo ---- */
#define HTTP_QUERY_CONTENT_TYPE 1
#define HTTP_QUERY_CONTENT_LENGTH 5
#define HTTP_QUERY_VERSION 18
#define HTTP_QUERY_STATUS_CODE 19
#define HTTP_QUERY_STATUS_TEXT 20
#define HTTP_QUERY_RAW_HEADERS 21
#define HTTP_QUERY_RAW_HEADERS_CRLF 22
#define HTTP_QUERY_CONTENT_ENCODING 29
#define HTTP_QUERY_LOCATION 33
#define HTTP_QUERY_CUSTOM 65535
#define HTTP_QUERY_FLAG_REQUEST_HEADERS 0x80000000
#define HTTP_QUERY_FLAG_NUMBER 0x20000000
#define HTTP_QUERY_FLAG_NUMBER64 0x08000000

static const char *qname(u32 l)
{
    switch (l) {
    case 1: return "Content-Type"; case 2: return "Content-Transfer-Encoding"; case 5: return "Content-Length";
    case 9: return "Date"; case 10: return "Expires"; case 11: return "Last-Modified"; case 23: return "Connection";
    case 29: return "Content-Encoding"; case 33: return "Location"; case 37: return "Server"; case 43: return "Set-Cookie";
    case 63: return "Transfer-Encoding"; case 41: return "Accept-Ranges"; case 54: return "Cache-Control"; case 46: return "ETag";
    }
    return NULL;
}

/* give a string in A or W form; len in bytes; Windows: on success len = bytes without the NUL */
static BOOL give_str(const char *s, size_t n, void *buf, u32 *len, int wide)
{
    if (wide) {
        wchar *w = utf8_to_w(s, n);
        u32 need = (u32)w_len(w) * 2;
        BOOL ok = TRUE;
        if (!buf || *len < need + 2) { *len = need + 2; w32_set_error(ERROR_INSUFFICIENT_BUFFER); ok = FALSE; }
        else { memcpy(buf, w, need + 2); *len = need; }
        proc_free(w);
        return ok;
    }
    if (!buf || *len < n + 1) { *len = (u32)n + 1; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, s, n); ((char *)buf)[n] = 0;
    *len = (u32)n;
    return TRUE;
}

static BOOL query_info(void *h, u32 level, void *buf, u32 *len, u32 *index, int wide)
{
    ihandle *r = get(h, I_REQUEST);
    if (!r) return FALSE;
    if (!len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    u32 base = level & 0xFFFF, mods = level & 0xFFFF0000;
    int idx = index ? (int)*index : 0;
    char tmp[32], custom[128] = "";
    const char *val = NULL;
    if (base == HTTP_QUERY_CUSTOM && buf) {      /* the name is in the buffer */
        if (wide) { char *a = w_to_utf8(buf, (size_t)-1); if (a) { size_t n = strlen(a) < 127 ? strlen(a) : 127; memcpy(custom, a, n); custom[n] = 0; proc_free(a); } }
        else { size_t n = strlen(buf) < 127 ? strlen(buf) : 127; memcpy(custom, buf, n); custom[n] = 0; }
    }
    if (mods & HTTP_QUERY_FLAG_REQUEST_HEADERS) {
        const char *nm = base == HTTP_QUERY_CUSTOM ? custom : qname(base);
        size_t nl = nm ? strlen(nm) : 0;
        for (const char *p = r->headers; nm && p && *p; ) {
            const char *e = strstr(p, "\r\n");
            size_t ll = e ? (size_t)(e - p) : strlen(p);
            int m = ll > nl && p[nl] == ':';
            for (size_t i = 0; m && i < nl; i++) if (tolower_((u8)p[i]) != tolower_((u8)nm[i])) m = 0;
            if (m) { const char *v = p + nl + 1; while (*v == ' ') v++; return give_str(v, (size_t)(p + ll - v), buf, len, wide); }
            p = e ? e + 2 : NULL;
        }
        w32_set_error(ERROR_HTTP_HEADER_NOT_FOUND);
        return FALSE;
    }
    if (!r->sent) { w32_set_error(ERROR_HTTP_HEADER_NOT_FOUND); return FALSE; }
    switch (base) {
    case HTTP_QUERY_STATUS_CODE: fmt_snprintf(tmp, sizeof tmp, "%d", http_status(r->req)); val = tmp; break;
    case HTTP_QUERY_STATUS_TEXT: val = http_reason(r->req); break;
    case HTTP_QUERY_VERSION: val = http_version(r->req); break;
    case HTTP_QUERY_RAW_HEADERS_CRLF: val = http_raw_headers(r->req); break;
    case HTTP_QUERY_RAW_HEADERS: {
        const char *raw = http_raw_headers(r->req);
        size_t n = strlen(raw), o = 0;
        char *t = proc_alloc(n + 2);
        for (size_t i = 0; i < n; i++) if (raw[i] != '\r') t[o++] = raw[i] == '\n' ? 0 : raw[i];
        while (o >= 2 && !t[o - 1] && !t[o - 2]) o--;
        BOOL ok;
        if (wide) {
            wchar *w = proc_alloc((o + 2) * 2);
            size_t wo = 0;
            for (size_t i = 0; i < o; ) { size_t l = strlen(t + i); wo += utf8_to_utf16(t + i, l, w + wo, l); w[wo++] = 0; i += l + 1; }
            w[wo++] = 0;
            u32 need = (u32)wo * 2;
            if (!buf || *len < need) { *len = need; w32_set_error(ERROR_INSUFFICIENT_BUFFER); ok = FALSE; } else { memcpy(buf, w, need); *len = need - 2; ok = TRUE; }
            proc_free(w);
        } else {
            t[o++] = 0;
            if (!buf || *len < o) { *len = (u32)o; w32_set_error(ERROR_INSUFFICIENT_BUFFER); ok = FALSE; } else { memcpy(buf, t, o); *len = (u32)o - 1; ok = TRUE; }
        }
        proc_free(t);
        return ok;
    }
    case HTTP_QUERY_CUSTOM: val = custom[0] ? http_header(r->req, custom, idx) : NULL; break;
    default: { const char *nm = qname(base); if (!nm) { w32_set_error(ERROR_INTERNET_INVALID_OPTION); return FALSE; } val = http_header(r->req, nm, idx); }
    }
    if (!val) { w32_set_error(ERROR_HTTP_HEADER_NOT_FOUND); return FALSE; }
    if (index) *index = (u32)idx + 1;
    if (mods & (HTTP_QUERY_FLAG_NUMBER | HTTP_QUERY_FLAG_NUMBER64)) {
        u64 v = 0;
        for (const char *p = val; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u64)(*p - '0');
        u32 need = mods & HTTP_QUERY_FLAG_NUMBER64 ? 8 : 4;
        if (!buf || *len < need) { *len = need; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        if (need == 8) *(u64 *)buf = v; else *(u32 *)buf = (u32)v;
        *len = need;
        return TRUE;
    }
    return give_str(val, strlen(val), buf, len, wide);
}
static BOOL WINAPI HttpQueryInfoW(void *h, u32 l, void *b, u32 *n, u32 *i) { return query_info(h, l, b, n, i, 1); }
static BOOL WINAPI HttpQueryInfoA(void *h, u32 l, void *b, u32 *n, u32 *i) { return query_info(h, l, b, n, i, 0); }

/* ---- options ---- */
#define INTERNET_OPTION_CONNECT_TIMEOUT 2
#define INTERNET_OPTION_SEND_TIMEOUT 5
#define INTERNET_OPTION_RECEIVE_TIMEOUT 6
#define INTERNET_OPTION_CONTEXT_VALUE 10
#define INTERNET_OPTION_SECURITY_FLAGS 31
#define INTERNET_OPTION_URL 34
#define INTERNET_OPTION_USER_AGENT 41
#define INTERNET_OPTION_HTTP_DECODING 65
#define INTERNET_OPTION_SECURITY_CERTIFICATE_STRUCT 32
#define INTERNET_OPTION_SERVER_CERT_CHAIN_CONTEXT 105
#define INTERNET_OPTION_USERNAME 28              /* the server's; password 29 */
#define INTERNET_OPTION_PROXY 38                 /* INTERNET_PROXY_INFO */
#define INTERNET_OPTION_PROXY_USERNAME 43        /* password 44 */
#define INTERNET_OPTION_CLIENT_CERT_CONTEXT 84
#define INTERNET_OPTION_ENABLE_HTTP_PROTOCOL 148
#define INTERNET_OPTION_HTTP_PROTOCOL_USED 149
#define HTTP_PROTOCOL_FLAG_HTTP2 2
typedef struct { u32 access; const void *proxy, *bypass; } PROXY_INFO;

static char *opt_text(const void *b, int wide) { return !b ? NULL : wide ? w_to_utf8(b, (size_t)-1) : str_dup(b); }
static BOOL set_option(void *h, u32 opt, const void *buf, u32 len, int wide)
{
    ihandle *w = h ? get(h, 0) : NULL;
    if (!h) return TRUE;                         /* global options: accepted */
    if (!w) return FALSE;
    u32 v = buf && len >= 4 ? *(const u32 *)buf : 0;
    switch (opt) {
    case INTERNET_OPTION_CONNECT_TIMEOUT: w->connect_to = (int)v; break;
    case INTERNET_OPTION_SEND_TIMEOUT: w->send_to = (int)v; break;
    case INTERNET_OPTION_RECEIVE_TIMEOUT: w->recv_to = (int)v; break;
    case INTERNET_OPTION_SECURITY_FLAGS: w->sec_all = v; w->sec_flags = v & (HTTP_IGNORE_UNKNOWN_CA | HTTP_IGNORE_WRONG_USAGE | HTTP_IGNORE_CN_INVALID | HTTP_IGNORE_DATE_INVALID); break;
    case INTERNET_OPTION_HTTP_DECODING: w->decoding = buf && len ? *(const u8 *)buf != 0 : 0; break;
    case INTERNET_OPTION_ENABLE_HTTP_PROTOCOL: w->http2 = (v & HTTP_PROTOCOL_FLAG_HTTP2) != 0; break;
    case INTERNET_OPTION_USERNAME: web_set(&w->web.user, opt_text(buf, wide)); break;
    case INTERNET_OPTION_USERNAME + 1: web_set(&w->web.pass, opt_text(buf, wide)); break;
    case INTERNET_OPTION_PROXY_USERNAME: web_set(&w->web.puser, opt_text(buf, wide)); break;
    case INTERNET_OPTION_PROXY_USERNAME + 1: web_set(&w->web.ppass, opt_text(buf, wide)); break;
    case INTERNET_OPTION_PROXY: {
        const PROXY_INFO *p = buf;
        if (!p || len < sizeof *p) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
        set_proxy(w, p->access, opt_text(p->proxy, wide), opt_text(p->bypass, wide));
        break;
    }
    case INTERNET_OPTION_CLIENT_CERT_CONTEXT: {
        if (buf && !crypt32_ctx_x509(buf)) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
        const void *old = w->web.cert;
        w->web.cert = buf ? crypt32_ctx_dup(buf) : NULL;
        if (old) crypt32_ctx_free(old);
        break;
    }
    case INTERNET_OPTION_CONTEXT_VALUE: w->context = buf ? *(const u64 *)buf : 0; break;
    }
    return TRUE;
}
static BOOL WINAPI InternetSetOptionW(void *h, u32 o, void *b, u32 l) { return set_option(h, o, b, l, 1); }
static BOOL WINAPI InternetSetOptionA(void *h, u32 o, void *b, u32 l) { return set_option(h, o, b, l, 0); }

static BOOL query_option(void *h, u32 opt, void *buf, u32 *len, int wide)
{
    ihandle *w = get(h, 0);
    if (!w || !len) return FALSE;
    u32 v;
    switch (opt) {
    case INTERNET_OPTION_CONNECT_TIMEOUT: v = (u32)w->connect_to; break;
    case INTERNET_OPTION_SEND_TIMEOUT: v = (u32)w->send_to; break;
    case INTERNET_OPTION_RECEIVE_TIMEOUT: v = (u32)w->recv_to; break;
    case INTERNET_OPTION_SECURITY_FLAGS: v = w->sec_flags | (w->req && http_tls_info(w->req) ? 0x20000001u : 0); break;   /* STRENGTH_STRONG | SECURE */
    case INTERNET_OPTION_HTTP_DECODING: v = (u32)w->decoding; break;
    case INTERNET_OPTION_HTTP_PROTOCOL_USED: v = w->req && http_is_http2(w->req) ? HTTP_PROTOCOL_FLAG_HTTP2 : 0; break;
    case INTERNET_OPTION_URL:
        if (w->req) return give_str(http_url_string(w->req), strlen(http_url_string(w->req)), buf, len, wide);
        w32_set_error(ERROR_INTERNET_INVALID_OPTION);
        return FALSE;
    case INTERNET_OPTION_CONTEXT_VALUE:
        if (!buf || *len < 8) { *len = 8; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        *(u64 *)buf = w->context; *len = 8;
        return TRUE;
    default: w32_set_error(ERROR_INTERNET_INVALID_OPTION); return FALSE;
    }
    if (!buf || *len < 4) { *len = 4; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    *(u32 *)buf = v; *len = 4;
    return TRUE;
}
static BOOL WINAPI InternetQueryOptionW(void *h, u32 o, void *b, u32 *l) { return query_option(h, o, b, l, 1); }
static BOOL WINAPI InternetQueryOptionA(void *h, u32 o, void *b, u32 *l) { return query_option(h, o, b, l, 0); }

/* ---- URL cracking (W: like WinHttpCrackUrl; A: the same in 8-bit) ---- */
typedef struct {
    u32 dwStructSize; void *lpszScheme; u32 dwSchemeLength; int nScheme; void *lpszHostName; u32 dwHostNameLength;
    u16 nPort; void *lpszUserName; u32 dwUserNameLength; void *lpszPassword; u32 dwPasswordLength;
    void *lpszUrlPath; u32 dwUrlPathLength; void *lpszExtraInfo; u32 dwExtraInfoLength;
} URLC;
static int part(const char *base, const char *src, u32 n, void **dst, u32 *dlen, const void *orig, int wide)
{
    if (!*dst) {
        if (*dlen) { *dst = wide ? (void *)((const wchar *)orig + (src - base)) : (void *)((const char *)orig + (src - base)); *dlen = n; }
        return 0;
    }
    if (*dlen <= n) { *dlen = n + 1; return -1; }
    for (u32 i = 0; i < n; i++) { if (wide) ((wchar *)*dst)[i] = (u8)src[i]; else ((char *)*dst)[i] = src[i]; }
    if (wide) ((wchar *)*dst)[n] = 0; else ((char *)*dst)[n] = 0;
    *dlen = n;
    return 0;
}
static BOOL crack(const char *u, const void *orig, URLC *uc, int wide)
{
    const char *s = strstr(u, "://");
    if (!s) { w32_set_error(ERROR_INTERNET_UNRECOGNIZED_SCHEME); return FALSE; }
    u32 sl = (u32)(s - u);
    int scheme = sl == 4 && !strncmp(u, "http", 4) ? 3 : sl == 5 && !strncmp(u, "https", 5) ? 4 : sl == 3 && !strncmp(u, "ftp", 3) ? 1 : sl == 4 && !strncmp(u, "file", 4) ? 9 : 0;
    const char *a = s + 3, *ae = a;
    while (*ae && *ae != '/' && *ae != '?' && *ae != '#') ae++;
    const char *at = NULL;
    for (const char *q = a; q < ae; q++) if (*q == '@') at = q;
    const char *user = a, *pass = a;
    u32 ul = 0, pl = 0;
    if (at) { const char *c = a; while (c < at && *c != ':') c++; ul = (u32)(c - a); if (c < at) { pass = c + 1; pl = (u32)(at - c - 1); } a = at + 1; }
    const char *he = a, *port = NULL;
    if (*a == '[') { while (he < ae && *he != ']') he++; if (he < ae) he++; } else while (he < ae && *he != ':') he++;
    if (he < ae && *he == ':') port = he + 1;
    u32 pv = scheme == 4 ? 443 : scheme == 3 ? 80 : scheme == 1 ? 21 : 0;
    if (port) { pv = 0; for (const char *q = port; q < ae; q++) pv = pv * 10 + (u32)(*q - '0'); }
    const char *pe = ae;
    while (*pe && *pe != '?' && *pe != '#') pe++;
    uc->nScheme = scheme ? scheme : -1;
    uc->nPort = (u16)pv;
    int bad = 0;
    bad |= part(u, u, sl, &uc->lpszScheme, &uc->dwSchemeLength, orig, wide);
    bad |= part(u, a, (u32)(he - a), &uc->lpszHostName, &uc->dwHostNameLength, orig, wide);
    bad |= part(u, user, ul, &uc->lpszUserName, &uc->dwUserNameLength, orig, wide);
    bad |= part(u, pass, pl, &uc->lpszPassword, &uc->dwPasswordLength, orig, wide);
    bad |= part(u, ae, (u32)(pe - ae), &uc->lpszUrlPath, &uc->dwUrlPathLength, orig, wide);
    bad |= part(u, pe, (u32)strlen(pe), &uc->lpszExtraInfo, &uc->dwExtraInfoLength, orig, wide);
    if (bad) { w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}
static BOOL WINAPI InternetCrackUrlA(const char *url, u32 len, u32 flags, URLC *uc)
{
    (void)flags;
    if (!url || !uc) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    size_t n = len ? len : strlen(url);
    char *u = proc_alloc(n + 1);
    memcpy(u, url, n); u[n] = 0;
    BOOL r = crack(u, url, uc, 0);
    proc_free(u);
    return r;
}
static BOOL WINAPI InternetCrackUrlW(const wchar *url, u32 len, u32 flags, URLC *uc)
{
    (void)flags;
    if (!url || !uc) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    size_t n = len ? len : w_len(url);
    char *u = proc_alloc(n + 1);                 /* one byte per character keeps the offsets (URLs are ASCII) */
    for (size_t i = 0; i < n; i++) u[i] = url[i] < 128 ? (char)url[i] : '?';
    u[n] = 0;
    BOOL r = crack(u, url, uc, 1);
    proc_free(u);
    return r;
}

static BOOL WINAPI InternetGetConnectedState(u32 *flags, u32 reserved) { (void)reserved; if (flags) *flags = 0x2; return TRUE; }   /* INTERNET_CONNECTION_LAN */
static BOOL WINAPI InternetCheckConnectionW(const wchar *u, u32 f, u32 r) { (void)u; (void)f; (void)r; return TRUE; }
static BOOL WINAPI InternetCheckConnectionA(const char *u, u32 f, u32 r) { (void)u; (void)f; (void)r; return TRUE; }
static u32 WINAPI InternetAttemptConnect(u32 r) { (void)r; return 0; }
static void *WINAPI InternetSetStatusCallbackW(void *h, void *cb) { ihandle *w = get(h, 0); if (!w) return (void *)(s64)-1; void *old = w->callback; w->callback = cb; return old; }
static BOOL WINAPI InternetGetLastResponseInfoW(u32 *err, wchar *buf, u32 *len) { if (err) *err = 0; if (len) { if (buf && *len) buf[0] = 0; *len = 0; } return TRUE; }
static BOOL WINAPI InternetGetLastResponseInfoA(u32 *err, char *buf, u32 *len) { if (err) *err = 0; if (len) { if (buf && *len) buf[0] = 0; *len = 0; } return TRUE; }

#define E(n) { #n, (void *)n }
static const export_t wininet_exports[] = {
    E(InternetOpenW), E(InternetOpenA), E(InternetConnectW), E(InternetConnectA), E(HttpOpenRequestW), E(HttpOpenRequestA),
    E(HttpAddRequestHeadersW), E(HttpAddRequestHeadersA), E(HttpSendRequestW), E(HttpSendRequestA), E(HttpQueryInfoW),
    E(HttpQueryInfoA), E(InternetReadFile), E(InternetQueryDataAvailable), E(InternetCloseHandle), E(InternetOpenUrlW),
    E(InternetOpenUrlA), E(InternetSetOptionW), E(InternetSetOptionA), E(InternetQueryOptionW), E(InternetQueryOptionA),
    E(InternetCrackUrlW), E(InternetCrackUrlA), E(InternetGetConnectedState), E(InternetCheckConnectionW),
    E(InternetCheckConnectionA), E(InternetAttemptConnect), E(InternetGetLastResponseInfoW), E(InternetGetLastResponseInfoA),
    { "InternetSetStatusCallbackW", (void *)InternetSetStatusCallbackW }, { "InternetSetStatusCallbackA", (void *)InternetSetStatusCallbackW },
    { "InternetSetStatusCallback", (void *)InternetSetStatusCallbackW },
    { NULL, NULL }
};
USER_DLL(wininet, "wininet.dll", wininet_exports);
