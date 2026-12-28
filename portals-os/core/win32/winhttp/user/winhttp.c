/*
 * winhttp.c - winhttp.dll for programs (part of portals.dll), over the
 * HTTP/1.1 and HTTP/2 client net/http (plain or TLS through net/tls, trust anchors from
 * crypt32's Root store):
 *
 *   WinHttpOpen / Connect / OpenRequest / AddRequestHeaders / SendRequest /
 *   WriteData / ReceiveResponse / QueryHeaders (status, text, raw headers,
 *   any header by WINHTTP_QUERY_* or CUSTOM, FLAG_NUMBER, request headers) /
 *   QueryDataAvailable / ReadData / CloseHandle, SetOption / QueryOption
 *   (security flags, redirect policy, decompression, timeouts, secure
 *   protocols, URL, server certificate, context value, user agent),
 *   SetTimeouts, CrackUrl, CreateUrl, CheckPlatform, SetStatusCallback,
 *   proxies (named, the user's, the environment's: webopts.c; CONNECT and
 *   Basic), SetCredentials / QueryAuthSchemes (Basic only), client
 *   certificates (CLIENT_CERT_CONTEXT), revocation (ENABLE_FEATURE).
 *
 * HTTP/2 is used if the program allows it (ENABLE_HTTP_PROTOCOL), as on
 * Windows. No proxy scripts: WinHttpGetProxyForUrl gives
 * ERROR_WINHTTP_AUTODETECTION_FAILED. No NTLM, Negotiate or Digest.
 *
 * Synchronous mode blocks in SendRequest (connect, TLS, request, response
 * headers) and ReadData. With WINHTTP_FLAG_ASYNC each call returns at once and
 * a worker thread does the work, then calls the status callback
 * (SENDREQUEST_COMPLETE, HEADERS_AVAILABLE, DATA_AVAILABLE, READ_COMPLETE,
 * WRITE_COMPLETE, REQUEST_ERROR, SECURE_FAILURE, HANDLE_CLOSING).
 * Redirects are followed (not HTTPS -> HTTP by default), Content-Encoding gzip
 * and deflate are decoded when WINHTTP_OPTION_DECOMPRESSION asks for it.
 */
#include "../../crypt32/user/w32int.h"
#include "webopts.h"

#define ERROR_WINHTTP_TIMEOUT 12002
#define ERROR_WINHTTP_INTERNAL_ERROR 12004
#define ERROR_WINHTTP_INVALID_URL 12005
#define ERROR_WINHTTP_UNRECOGNIZED_SCHEME 12006
#define ERROR_WINHTTP_NAME_NOT_RESOLVED 12007
#define ERROR_WINHTTP_INVALID_OPTION 12009
#define ERROR_WINHTTP_OPERATION_CANCELLED 12017
#define ERROR_WINHTTP_INCORRECT_HANDLE_TYPE 12018
#define ERROR_WINHTTP_INCORRECT_HANDLE_STATE 12019
#define ERROR_WINHTTP_CANNOT_CONNECT 12029
#define ERROR_WINHTTP_CONNECTION_ERROR 12030
#define ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED 12044
#define ERROR_WINHTTP_HEADER_NOT_FOUND 12150
#define ERROR_WINHTTP_INVALID_SERVER_RESPONSE 12152
#define ERROR_WINHTTP_REDIRECT_FAILED 12156
#define ERROR_WINHTTP_SECURE_FAILURE 12175
#define ERROR_WINHTTP_AUTODETECTION_FAILED 12180

#define WINHTTP_FLAG_ASYNC 0x10000000
#define WINHTTP_FLAG_SECURE 0x00800000
#define WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING 0x00000800
#define WINHTTP_CALLBACK_STATUS_SECURE_FAILURE 0x00010000
#define WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE 0x00020000
#define WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE 0x00040000
#define WINHTTP_CALLBACK_STATUS_READ_COMPLETE 0x00080000
#define WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE 0x00100000
#define WINHTTP_CALLBACK_STATUS_REQUEST_ERROR 0x00200000
#define WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE 0x00400000
#define WINHTTP_CALLBACK_STATUS_REDIRECT 0x00004000
#define WINHTTP_CALLBACK_FLAG_INVALID_CERT 0x2
#define WINHTTP_CALLBACK_FLAG_CERT_REVOKED 0x4
#define WINHTTP_CALLBACK_FLAG_INVALID_CA 0x8
#define WINHTTP_CALLBACK_FLAG_CERT_CN_INVALID 0x10
#define WINHTTP_CALLBACK_FLAG_CERT_DATE_INVALID 0x20
#define WINHTTP_CALLBACK_FLAG_CERT_WRONG_USAGE 0x40
#define WINHTTP_CALLBACK_FLAG_SECURITY_CHANNEL_ERROR 0x80000000
#define API_RECEIVE_RESPONSE 1
#define API_QUERY_DATA_AVAILABLE 2
#define API_READ_DATA 3
#define API_WRITE_DATA 4
#define API_SEND_REQUEST 5

typedef void (WINAPI *status_cb)(void *h, uptr ctx, u32 status, void *info, u32 len);

enum { H_SESSION = 1, H_CONNECT, H_REQUEST };
enum { R_NEW, R_SENT, R_HEADERS, R_ERROR };
#define WH_MAGIC 0x57485454u
typedef struct whandle {
    u32 magic;
    int type;
    struct whandle *parent;
    volatile int refs, closed;
    ulock_t lock;
    /* settings (copied to children when they are made) */
    int async;
    char *agent;
    int connect_to, send_to, recv_to;
    u32 sec_flags, protocols;
    int redirect_policy, max_redirects, decompress, no_redirects;
    int http2, revocation;
    web_cfg web;                                 /* proxy, passwords, client certificate */
    status_cb cb; u32 cb_flags;
    u64 context;
    /* connect */
    char *host; u16 port;
    /* request */
    char *verb, *path, *headers;
    int secure;
    http_req *req;
    u8 *body; size_t body_len, body_total;
    int state;
    volatile int cancel;
    HANDLE worker;
} whandle;

static void wh_log(const char *fmt, ...)
{
    char b[220];
    va_list ap;
    va_start(ap, fmt);
    int n = fmt_vsnprintf(b, sizeof b - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 3) n = (int)sizeof b - 3;
    b[n] = '\n'; b[n + 1] = 0;
    sys_debug(b);
}

static whandle *get(void *h, int type)
{
    whandle *w = h;
    if (!w || w->magic != WH_MAGIC || w->closed || (type && w->type != type)) {
        w32_set_error(w && w->magic == WH_MAGIC ? ERROR_WINHTTP_INCORRECT_HANDLE_TYPE : ERROR_INVALID_HANDLE);
        return NULL;
    }
    return w;
}

static whandle *new_handle(int type, whandle *parent)
{
    whandle *w = proc_alloc(sizeof *w);
    if (!w) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (parent) {
        *w = *parent;                            /* inherit the settings and the callback */
        web_cfg_copy(&w->web, &parent->web);
        w->agent = parent->agent ? str_dup(parent->agent) : NULL;
        w->host = parent->host ? str_dup(parent->host) : NULL;
        w->verb = w->path = w->headers = NULL; w->req = NULL; w->body = NULL; w->body_len = w->body_total = 0;
        w->worker = NULL; w->context = 0; w->state = R_NEW; w->cancel = 0;
        __atomic_add_fetch(&parent->refs, 1, __ATOMIC_SEQ_CST);
    } else {
        memset(w, 0, sizeof *w);
        w->connect_to = 60000; w->send_to = 30000; w->recv_to = 30000;
        w->redirect_policy = 1; w->max_redirects = 10;
    }
    w->magic = WH_MAGIC;
    w->type = type;
    w->parent = parent;
    w->refs = 1;
    w->closed = 0;
    w->lock.v = 0;
    return w;
}

static void release(whandle *w)
{
    while (w && __atomic_sub_fetch(&w->refs, 1, __ATOMIC_SEQ_CST) == 0) {
        whandle *p = w->parent;
        http_req_free(w->req);
        if (w->type == H_SESSION) http_pool_trim();
        web_cfg_free(&w->web);
        proc_free(w->agent); proc_free(w->host); proc_free(w->verb); proc_free(w->path); proc_free(w->headers); proc_free(w->body);
        w->magic = 0;
        proc_free(w);
        w = p;
    }
}

static void notify(whandle *w, u32 status, void *info, u32 len)
{
    if (w->cb && (w->cb_flags & status)) w->cb(w, w->context, status, info, len);
}

static u32 map_error(whandle *w, int e)
{
    switch (e) {
    case HTTP_E_RESOLVE: return ERROR_WINHTTP_NAME_NOT_RESOLVED;
    case HTTP_E_CONNECT: return ERROR_WINHTTP_CANNOT_CONNECT;
    case HTTP_E_TIMEOUT: return ERROR_WINHTTP_TIMEOUT;
    case HTTP_E_CERT: case HTTP_E_TLS: {
        if (e == HTTP_E_TLS && w->req && http_client_cert_wanted(w->req)) return ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED;
        u32 flags = WINHTTP_CALLBACK_FLAG_SECURITY_CHANNEL_ERROR;
        int ce = w->req ? http_cert_error(w->req) : 0;
        if (e == HTTP_E_CERT) {
            flags = ce == X509_E_UNTRUSTED || ce == X509_E_PARTIAL ? WINHTTP_CALLBACK_FLAG_INVALID_CA :
                    ce == X509_E_HOSTNAME ? WINHTTP_CALLBACK_FLAG_CERT_CN_INVALID : ce == X509_E_EXPIRED ? WINHTTP_CALLBACK_FLAG_CERT_DATE_INVALID :
                    ce == X509_E_USAGE ? WINHTTP_CALLBACK_FLAG_CERT_WRONG_USAGE : ce == X509_E_REVOKED ? WINHTTP_CALLBACK_FLAG_CERT_REVOKED : WINHTTP_CALLBACK_FLAG_INVALID_CERT;
            wh_log("[winhttp] %s: server certificate refused: %s", w->host, x509_error_names[ce]);
        } else wh_log("[winhttp] %s: TLS failed: %s", w->host, tls_error_name(w->req ? http_tls_error(w->req) : 0));
        notify(w, WINHTTP_CALLBACK_STATUS_SECURE_FAILURE, &flags, 4);
        return ERROR_WINHTTP_SECURE_FAILURE;
    }
    case HTTP_E_PROTOCOL: case HTTP_E_DECODE: return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
    case HTTP_E_REDIRECTS: return ERROR_WINHTTP_REDIRECT_FAILED;
    case HTTP_E_URL: return ERROR_WINHTTP_INVALID_URL;
    case HTTP_E_NOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case HTTP_E_CANCELLED: return ERROR_WINHTTP_OPERATION_CANCELLED;
    }
    return ERROR_WINHTTP_CONNECTION_ERROR;
}

/* WINHTTP_ACCESS_TYPE: 0 the default, 1 none, 3 this one, 4 automatic (a script would be asked first: the default) */
static void set_proxy(whandle *w, u32 access, const wchar *proxy, const wchar *bypass)
{
    w->web.mode = access == 1 ? WP_NONE : access == 3 ? WP_NAMED : WP_DEFAULT;
    web_set(&w->web.proxy, access == 3 && proxy ? w_to_utf8(proxy, (size_t)-1) : NULL);
    web_set(&w->web.bypass, access == 3 && bypass ? w_to_utf8(bypass, (size_t)-1) : NULL);
}

/* ---- handles ---------------------------------------------------------------------------- */
static void *WINAPI WinHttpOpen(const wchar *agent, u32 access, const wchar *proxy, const wchar *bypass, u32 flags)
{
    if (access == 3 && (!proxy || !*proxy)) { w32_set_error(ERROR_INVALID_PARAMETER); return NULL; }
    if (!http_roots) http_roots = crypt32_roots;
    whandle *w = new_handle(H_SESSION, NULL);
    if (!w) return NULL;
    w->agent = agent ? w_to_utf8(agent, (size_t)-1) : NULL;
    w->async = (flags & WINHTTP_FLAG_ASYNC) != 0;
    set_proxy(w, access, proxy, bypass);
    return w;
}

static void *WINAPI WinHttpConnect(void *hs, const wchar *server, u16 port, u32 reserved)
{
    (void)reserved;
    whandle *s = get(hs, H_SESSION);
    if (!s) return NULL;
    if (!server || !*server) { w32_set_error(ERROR_WINHTTP_INVALID_URL); return NULL; }
    whandle *c = new_handle(H_CONNECT, s);
    if (!c) return NULL;
    c->host = w_to_utf8(server, (size_t)-1);
    c->port = port;
    return c;
}

static void *WINAPI WinHttpOpenRequest(void *hc, const wchar *verb, const wchar *object, const wchar *version,
                                       const wchar *referrer, const wchar **accept, u32 flags)
{
    (void)version;
    whandle *c = get(hc, H_CONNECT);
    if (!c) return NULL;
    whandle *r = new_handle(H_REQUEST, c);
    if (!r) return NULL;
    r->verb = verb && *verb ? w_to_utf8(verb, (size_t)-1) : str_dup("GET");
    r->path = object && *object ? w_to_utf8(object, (size_t)-1) : str_dup("/");
    r->secure = (flags & WINHTTP_FLAG_SECURE) != 0;
    if (referrer && *referrer) {
        char *ref = w_to_utf8(referrer, (size_t)-1);
        size_t n = strlen(ref) + 16;
        r->headers = proc_alloc(n);
        fmt_snprintf(r->headers, n, "Referer: %s\r\n", ref);
        proc_free(ref);
    }
    if (accept && accept[0]) {
        char line[512] = "Accept: ";
        size_t o = 8;
        for (int i = 0; accept[i] && o < 400; i++) {
            char *a = w_to_utf8(accept[i], (size_t)-1);
            o += (size_t)fmt_snprintf(line + o, sizeof line - o, "%s%s", i ? ", " : "", a);
            proc_free(a);
        }
        fmt_snprintf(line + o, sizeof line - o, "\r\n");
        size_t old = r->headers ? strlen(r->headers) : 0, add = strlen(line);
        char *nh = proc_realloc(r->headers, old + add + 1);
        if (nh) { memcpy(nh + old, line, add + 1); r->headers = nh; }
    }
    return r;
}

static BOOL WINAPI WinHttpCloseHandle(void *h)
{
    whandle *w = h;
    if (!w || w->magic != WH_MAGIC || w->closed) { w32_set_error(ERROR_INVALID_HANDLE); return FALSE; }
    w->closed = 1;
    w->cancel = 1;
    if (w->worker) { imp_WaitForSingleObject()(w->worker, 0xFFFFFFFF); imp_CloseHandle()(w->worker); w->worker = NULL; }
    void *hv = w;
    notify(w, WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING, &hv, sizeof hv);
    release(w);
    return TRUE;
}

static int add_headers(whandle *r, const wchar *h, u32 len)
{
    if (!h) return 0;
    char *a = w_to_utf8(h, len == 0xFFFFFFFF || len == 0 ? (size_t)-1 : len);
    if (!a) return -1;
    size_t old = r->headers ? strlen(r->headers) : 0, add = strlen(a);
    char *n = proc_realloc(r->headers, old + add + 3);
    if (!n) { proc_free(a); return -1; }
    memcpy(n + old, a, add);
    size_t t = old + add;
    while (t > old && (n[t - 1] == '\n' || n[t - 1] == '\r')) t--;   /* normalise to CRLF at the end */
    if (t > old) { n[t++] = '\r'; n[t++] = '\n'; }
    n[t] = 0;
    r->headers = n;
    proc_free(a);
    return 0;
}

static BOOL WINAPI WinHttpAddRequestHeaders(void *h, const wchar *headers, u32 len, u32 mods)
{
    (void)mods;
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (add_headers(r, headers, len)) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    return TRUE;
}

/* the work of SendRequest (+ the body, if complete): connect, TLS, request, headers */
static u32 do_send(whandle *r)
{
    char url[600];
    int def = (r->secure && r->port == 443) || (!r->secure && r->port == 80) || !r->port;
    int v6 = strchr(r->host, ':') != NULL;
    if (def) fmt_snprintf(url, sizeof url, "%s://%s%s%s%s", r->secure ? "https" : "http", v6 ? "[" : "", r->host, v6 ? "]" : "", r->path[0] == '/' ? "" : "/");
    else fmt_snprintf(url, sizeof url, "%s://%s%s%s:%u%s", r->secure ? "https" : "http", v6 ? "[" : "", r->host, v6 ? "]" : "", r->port, r->path[0] == '/' ? "" : "/");
    size_t ul = strlen(url), pl = strlen(r->path);
    char *full = proc_alloc(ul + pl + 1);
    memcpy(full, url, ul); memcpy(full + ul, r->path, pl + 1);
    http_req_free(r->req);
    r->req = http_req_new(r->verb, full);
    if (!r->req) { proc_free(full); return ERROR_WINHTTP_INVALID_URL; }
    if (r->headers) http_add_headers(r->req, r->headers);
    http_opts o;
    memset(&o, 0, sizeof o);
    o.max_redirects = r->no_redirects || r->redirect_policy == 0 ? 0 : r->max_redirects;
    o.decompress = r->decompress;
    o.cert_ignore = r->sec_flags & (HTTP_IGNORE_UNKNOWN_CA | HTTP_IGNORE_WRONG_USAGE | HTTP_IGNORE_CN_INVALID | HTTP_IGNORE_DATE_INVALID);
    o.connect_timeout = r->connect_to; o.recv_timeout = r->recv_to; o.send_timeout = r->send_to;
    o.user_agent = r->agent;
    if (r->protocols) {
        o.tls_min = r->protocols & 0x800 ? TLS_V12 : TLS_V13;
        o.tls_max = r->protocols & 0x2000 ? TLS_V13 : TLS_V12;
    }
    o.cancel = &r->cancel;
    o.http2 = r->http2;
    o.check_revocation = r->revocation && !(r->sec_flags & 0x80);               /* SECURITY_FLAG_IGNORE_REVOCATION */
    web_req wr;
    web_begin(&wr, &r->web, full, &o);
    proc_free(full);
    web_auth(r->req, &r->web);
    int e = http_execute(r->req, r->body, r->body_len, &o);
    web_end(&wr);
    if (e) { r->state = R_ERROR; return map_error(r, e); }
    const tls_info *ti = http_tls_info(r->req);
    wh_log("[winhttp] %s %s -> %d%s%s%s", r->verb, http_url_string(r->req), http_status(r->req),
           ti ? " (" : "", ti ? ti->suite_name : "", ti ? ")" : "");
    r->state = R_HEADERS;
    return 0;
}

typedef struct { whandle *r; int api; void *buf; u32 len; } job;

static u32 WINAPI worker_main(void *arg)
{
    job *j = arg;
    whandle *r = j->r;
    u32 err = 0;
    struct { u64 result; u32 error; } ar;
    switch (j->api) {
    case API_SEND_REQUEST:
        if (r->body_len == r->body_total) err = do_send(r);
        if (!err) notify(r, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, NULL, 0);
        break;
    case API_WRITE_DATA: {
        u32 n = j->len;
        notify(r, WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, &n, 4);
        break;
    }
    case API_RECEIVE_RESPONSE:
        if (r->state == R_SENT || r->state == R_NEW) err = do_send(r);
        if (!err) notify(r, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, NULL, 0);
        break;
    case API_QUERY_DATA_AVAILABLE: {
        int n = http_available(r->req);
        if (n < 0) err = map_error(r, n);
        else { u32 a = (u32)n; notify(r, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, &a, 4); }
        break;
    }
    case API_READ_DATA: {
        u32 total = 0;
        while (total < j->len) {
            int n = http_read(r->req, (u8 *)j->buf + total, j->len - total);
            if (n < 0) { err = map_error(r, n); break; }
            if (n == 0) break;
            total += (u32)n;
            break;                                /* like WinHTTP: what is there, not necessarily all */
        }
        if (!err) notify(r, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, j->buf, total);
        break;
    }
    }
    if (err && !r->closed) {
        ar.result = (u64)j->api; ar.error = err;
        notify(r, WINHTTP_CALLBACK_STATUS_REQUEST_ERROR, &ar, sizeof ar);
    }
    proc_free(j);
    release(r);
    return 0;
}

static BOOL start_async(whandle *r, int api, void *buf, u32 len)
{
    if (r->worker) { imp_WaitForSingleObject()(r->worker, 0xFFFFFFFF); imp_CloseHandle()(r->worker); r->worker = NULL; }
    job *j = proc_alloc(sizeof *j);
    if (!j) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    j->r = r; j->api = api; j->buf = buf; j->len = len;
    __atomic_add_fetch(&r->refs, 1, __ATOMIC_SEQ_CST);
    r->worker = imp_CreateThread()(NULL, 512 * 1024, worker_main, j, 0, NULL);
    if (!r->worker) { proc_free(j); release(r); w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    return TRUE;
}

static BOOL WINAPI WinHttpSendRequest(void *h, const wchar *headers, u32 hlen, void *opt, u32 olen, u32 total, uptr ctx)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (r->state != R_NEW && r->state != R_HEADERS && r->state != R_ERROR) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    if (headers && add_headers(r, headers, hlen)) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    r->context = ctx;
    proc_free(r->body);
    r->body = NULL; r->body_len = 0;
    r->body_total = total > olen ? total : olen;
    if (r->body_total) {
        r->body = proc_alloc(r->body_total);
        if (!r->body) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
        if (olen && opt) memcpy(r->body, opt, olen);
        r->body_len = olen;
    }
    r->state = R_SENT;
    if (r->async) return start_async(r, API_SEND_REQUEST, NULL, 0);
    if (r->body_len == r->body_total) {
        u32 e = do_send(r);
        if (e) { w32_set_error(e); return FALSE; }
    }
    return TRUE;
}

static BOOL WINAPI WinHttpWriteData(void *h, const void *buf, u32 len, u32 *written)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (r->body_len + len > r->body_total) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    memcpy(r->body + r->body_len, buf, len);
    r->body_len += len;
    if (written) *written = len;
    if (r->async) return start_async(r, API_WRITE_DATA, NULL, len);
    return TRUE;
}

static BOOL WINAPI WinHttpReceiveResponse(void *h, void *reserved)
{
    (void)reserved;
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (r->async) return start_async(r, API_RECEIVE_RESPONSE, NULL, 0);
    if (r->state == R_SENT) {
        u32 e = do_send(r);
        if (e) { w32_set_error(e); return FALSE; }
    }
    if (r->state != R_HEADERS) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    return TRUE;
}

static BOOL WINAPI WinHttpQueryDataAvailable(void *h, u32 *avail)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (r->state != R_HEADERS) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    if (r->async) return start_async(r, API_QUERY_DATA_AVAILABLE, NULL, 0);
    int n = http_available(r->req);
    if (n < 0) { w32_set_error(map_error(r, n)); return FALSE; }
    if (avail) *avail = (u32)n;
    return TRUE;
}

static BOOL WINAPI WinHttpReadData(void *h, void *buf, u32 len, u32 *got)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (r->state != R_HEADERS) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    if (got) *got = 0;
    if (r->async) return start_async(r, API_READ_DATA, buf, len);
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

/* ---- headers ------------------------------------------------------------------------------- */
#define WINHTTP_QUERY_MIME_VERSION 0
#define WINHTTP_QUERY_CONTENT_TYPE 1
#define WINHTTP_QUERY_CONTENT_TRANSFER_ENCODING 2
#define WINHTTP_QUERY_CONTENT_LENGTH 5
#define WINHTTP_QUERY_CONTENT_LANGUAGE 6
#define WINHTTP_QUERY_DATE 9
#define WINHTTP_QUERY_EXPIRES 10
#define WINHTTP_QUERY_LAST_MODIFIED 11
#define WINHTTP_QUERY_VERSION 18
#define WINHTTP_QUERY_STATUS_CODE 19
#define WINHTTP_QUERY_STATUS_TEXT 20
#define WINHTTP_QUERY_RAW_HEADERS 21
#define WINHTTP_QUERY_RAW_HEADERS_CRLF 22
#define WINHTTP_QUERY_CONNECTION 23
#define WINHTTP_QUERY_CONTENT_ENCODING 29
#define WINHTTP_QUERY_LOCATION 33
#define WINHTTP_QUERY_SERVER 37
#define WINHTTP_QUERY_USER_AGENT 39
#define WINHTTP_QUERY_SET_COOKIE 43
#define WINHTTP_QUERY_TRANSFER_ENCODING 63
#define WINHTTP_QUERY_CUSTOM 65535
#define WINHTTP_QUERY_FLAG_REQUEST_HEADERS 0x80000000
#define WINHTTP_QUERY_FLAG_SYSTEMTIME 0x40000000
#define WINHTTP_QUERY_FLAG_NUMBER 0x20000000
#define WINHTTP_QUERY_FLAG_NUMBER64 0x08000000

static const char *level_name(u32 level)
{
    switch (level) {
    case WINHTTP_QUERY_MIME_VERSION: return "MIME-Version";
    case WINHTTP_QUERY_CONTENT_TYPE: return "Content-Type";
    case WINHTTP_QUERY_CONTENT_TRANSFER_ENCODING: return "Content-Transfer-Encoding";
    case WINHTTP_QUERY_CONTENT_LENGTH: return "Content-Length";
    case WINHTTP_QUERY_CONTENT_LANGUAGE: return "Content-Language";
    case WINHTTP_QUERY_DATE: return "Date";
    case WINHTTP_QUERY_EXPIRES: return "Expires";
    case WINHTTP_QUERY_LAST_MODIFIED: return "Last-Modified";
    case WINHTTP_QUERY_CONNECTION: return "Connection";
    case WINHTTP_QUERY_CONTENT_ENCODING: return "Content-Encoding";
    case WINHTTP_QUERY_LOCATION: return "Location";
    case WINHTTP_QUERY_SERVER: return "Server";
    case WINHTTP_QUERY_USER_AGENT: return "User-Agent";
    case WINHTTP_QUERY_SET_COOKIE: return "Set-Cookie";
    case WINHTTP_QUERY_TRANSFER_ENCODING: return "Transfer-Encoding";
    case 41: return "Accept-Ranges"; case 54: return "Cache-Control"; case 34: return "Referer"; case 46: return "Etag";
    }
    return NULL;
}

/* a string result (UTF-16, lengths in bytes) */
static BOOL give_w(const char *s, size_t n, void *buf, u32 *len)
{
    wchar *w = utf8_to_w(s, n);
    if (!w) { w32_set_error(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    u32 need = (u32)(w_len(w) * 2);
    if (!buf || *len < need + 2) { *len = need + 2; proc_free(w); w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, w, need + 2);
    *len = need;
    proc_free(w);
    return TRUE;
}

static BOOL WINAPI WinHttpQueryHeaders(void *h, u32 level, const wchar *name, void *buf, u32 *len, u32 *index)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (!len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    u32 base = level & 0xFFFF, mods = level & 0xFFFF0000;
    int idx = index ? (int)*index : 0;
    const char *val = NULL;
    char tmp[32];
    if (mods & WINHTTP_QUERY_FLAG_REQUEST_HEADERS) {
        /* request headers: from what the program added */
        const char *nm = base == WINHTTP_QUERY_CUSTOM ? NULL : level_name(base);
        char *n8 = base == WINHTTP_QUERY_CUSTOM && name ? w_to_utf8(name, (size_t)-1) : NULL;
        if (!nm) nm = n8;
        BOOL ok = FALSE;
        size_t nl = nm ? strlen(nm) : 0;
        for (const char *p = r->headers; nm && p && *p; ) {
            const char *e = strstr(p, "\r\n");
            size_t ll = e ? (size_t)(e - p) : strlen(p);
            if (ll > nl && p[nl] == ':') {
                int m = 1;
                for (size_t i = 0; i < nl; i++) if (tolower_((u8)p[i]) != tolower_((u8)nm[i])) m = 0;
                if (m) { const char *v = p + nl + 1; while (*v == ' ') v++; ok = give_w(v, (size_t)(p + ll - v), buf, len); proc_free(n8); return ok; }
            }
            p = e ? e + 2 : NULL;
        }
        proc_free(n8);
        w32_set_error(ERROR_WINHTTP_HEADER_NOT_FOUND);
        return FALSE;
    }
    if (r->state != R_HEADERS || !r->req) { w32_set_error(ERROR_WINHTTP_INCORRECT_HANDLE_STATE); return FALSE; }
    switch (base) {
    case WINHTTP_QUERY_STATUS_CODE: fmt_snprintf(tmp, sizeof tmp, "%d", http_status(r->req)); val = tmp; break;
    case WINHTTP_QUERY_STATUS_TEXT: val = http_reason(r->req); break;
    case WINHTTP_QUERY_VERSION: val = http_version(r->req); break;
    case WINHTTP_QUERY_RAW_HEADERS_CRLF: {
        const char *raw = http_raw_headers(r->req);
        return give_w(raw, strlen(raw), buf, len);
    }
    case WINHTTP_QUERY_RAW_HEADERS: {               /* NUL between lines, two at the end */
        const char *raw = http_raw_headers(r->req);
        size_t n = strlen(raw);
        char *t = proc_alloc(n + 2);
        size_t o = 0;
        for (size_t i = 0; i < n; i++) {
            if (raw[i] == '\r') continue;
            t[o++] = raw[i] == '\n' ? 0 : raw[i];
        }
        while (o >= 2 && !t[o - 1] && !t[o - 2]) o--;
        t[o++] = 0;
        wchar *w = proc_alloc((o + 1) * 2);
        size_t wo = 0;
        for (size_t i = 0; i < o; ) {
            size_t l = strlen(t + i);
            wo += utf8_to_utf16(t + i, l, w + wo, l);
            w[wo++] = 0;
            i += l + 1;
        }
        proc_free(t);
        u32 need = (u32)wo * 2;
        BOOL ok = TRUE;
        if (!buf || *len < need) { *len = need; w32_set_error(ERROR_INSUFFICIENT_BUFFER); ok = FALSE; }
        else { memcpy(buf, w, need); *len = need - 2; }
        proc_free(w);
        return ok;
    }
    case WINHTTP_QUERY_CUSTOM: {
        char *n8 = name ? w_to_utf8(name, (size_t)-1) : NULL;
        val = n8 ? http_header(r->req, n8, idx) : NULL;
        proc_free(n8);
        break;
    }
    default: {
        const char *nm = level_name(base);
        if (!nm) { w32_set_error(ERROR_WINHTTP_INVALID_OPTION); return FALSE; }
        val = http_header(r->req, nm, idx);
    }
    }
    if (!val) { w32_set_error(ERROR_WINHTTP_HEADER_NOT_FOUND); return FALSE; }
    if (index && base != WINHTTP_QUERY_STATUS_CODE && base != WINHTTP_QUERY_STATUS_TEXT && base != WINHTTP_QUERY_VERSION) *index = (u32)idx + 1;
    if (mods & (WINHTTP_QUERY_FLAG_NUMBER | WINHTTP_QUERY_FLAG_NUMBER64)) {
        u64 v = 0;
        for (const char *p = val; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u64)(*p - '0');
        u32 need = mods & WINHTTP_QUERY_FLAG_NUMBER64 ? 8 : 4;
        if (!buf || *len < need) { *len = need; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
        if (need == 8) *(u64 *)buf = v; else *(u32 *)buf = (u32)v;
        *len = need;
        return TRUE;
    }
    return give_w(val, strlen(val), buf, len);
}

/* ---- options --------------------------------------------------------------------------------- */
#define WINHTTP_OPTION_CONNECT_TIMEOUT 3
#define WINHTTP_OPTION_SEND_TIMEOUT 5
#define WINHTTP_OPTION_RECEIVE_TIMEOUT 7
#define WINHTTP_OPTION_SECURITY_FLAGS 31
#define WINHTTP_OPTION_URL 34
#define WINHTTP_OPTION_USER_AGENT 41
#define WINHTTP_OPTION_PROXY 38
#define WINHTTP_OPTION_CONTEXT_VALUE 45
#define WINHTTP_OPTION_CLIENT_CERT_CONTEXT 47
#define WINHTTP_OPTION_DISABLE_FEATURE 63
#define WINHTTP_OPTION_SERVER_CERT_CONTEXT 78
#define WINHTTP_OPTION_ENABLE_FEATURE 79
#define WINHTTP_OPTION_SECURE_PROTOCOLS 84
#define WINHTTP_OPTION_REDIRECT_POLICY 88
#define WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS 89
#define WINHTTP_OPTION_DECOMPRESSION 118
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#define WINHTTP_OPTION_HTTP_PROTOCOL_USED 134
#define WINHTTP_OPTION_USERNAME 0x1000           /* server; +1 password; +2, +3 the proxy's */
#define WINHTTP_DISABLE_REDIRECTS 2
#define WINHTTP_ENABLE_SSL_REVOCATION 1
#define WINHTTP_PROTOCOL_FLAG_HTTP2 1
typedef struct { u32 dwAccessType; wchar *lpszProxy, *lpszProxyBypass; } PROXY_INFO;

static BOOL WINAPI WinHttpSetOption(void *h, u32 opt, const void *buf, u32 len)
{
    whandle *w = get(h, 0);
    if (!w) return FALSE;
    u32 v = buf && len >= 4 ? *(const u32 *)buf : 0;
    switch (opt) {
    case WINHTTP_OPTION_CONNECT_TIMEOUT: w->connect_to = (int)v; return TRUE;
    case WINHTTP_OPTION_SEND_TIMEOUT: w->send_to = (int)v; return TRUE;
    case WINHTTP_OPTION_RECEIVE_TIMEOUT: w->recv_to = (int)v; return TRUE;
    case WINHTTP_OPTION_SECURITY_FLAGS: w->sec_flags = v; return TRUE;
    case WINHTTP_OPTION_CONTEXT_VALUE: w->context = buf ? *(const u64 *)buf : 0; return TRUE;
    case WINHTTP_OPTION_DISABLE_FEATURE: if (v & WINHTTP_DISABLE_REDIRECTS) w->no_redirects = 1; return TRUE;
    case WINHTTP_OPTION_SECURE_PROTOCOLS: w->protocols = v; return TRUE;
    case WINHTTP_OPTION_REDIRECT_POLICY: w->redirect_policy = (int)v; return TRUE;
    case WINHTTP_OPTION_MAX_HTTP_AUTOMATIC_REDIRECTS: w->max_redirects = (int)v; return TRUE;
    case WINHTTP_OPTION_DECOMPRESSION: w->decompress = v != 0; return TRUE;
    case WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL: w->http2 = (v & WINHTTP_PROTOCOL_FLAG_HTTP2) != 0; return TRUE;   /* (there is no HTTP/3) */
    case WINHTTP_OPTION_ENABLE_FEATURE: if (v & WINHTTP_ENABLE_SSL_REVOCATION) w->revocation = 1; return TRUE;
    case WINHTTP_OPTION_PROXY: {
        const PROXY_INFO *p = buf;
        if (!p || len < sizeof *p || (p->dwAccessType == 3 && (!p->lpszProxy || !*p->lpszProxy))) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
        set_proxy(w, p->dwAccessType, p->lpszProxy, p->lpszProxyBypass);
        return TRUE;
    }
    case WINHTTP_OPTION_CLIENT_CERT_CONTEXT: {
        if (buf && !crypt32_ctx_x509(buf)) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
        const void *old = w->web.cert;
        w->web.cert = buf ? crypt32_ctx_dup(buf) : NULL;
        if (old) crypt32_ctx_free(old);
        return TRUE;
    }
    case WINHTTP_OPTION_USERNAME: case WINHTTP_OPTION_USERNAME + 1: case WINHTTP_OPTION_USERNAME + 2: case WINHTTP_OPTION_USERNAME + 3: {
        char **f[4] = { &w->web.user, &w->web.pass, &w->web.puser, &w->web.ppass };
        web_set(f[opt - WINHTTP_OPTION_USERNAME], buf ? w_to_utf8(buf, len && ((const wchar *)buf)[len - 1] ? len : (size_t)-1) : NULL);
        return TRUE;
    }
    case WINHTTP_OPTION_USER_AGENT: proc_free(w->agent); w->agent = w_to_utf8(buf, len ? len : (size_t)-1); return TRUE;
    }
    return TRUE;                                 /* unknown options are accepted, like many WinHTTP versions */
}

static BOOL give_opt(const void *src, u32 n, void *buf, u32 *len)
{
    if (!len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *len < n) { *len = n; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, src, n);
    *len = n;
    return TRUE;
}

static BOOL WINAPI WinHttpQueryOption(void *h, u32 opt, void *buf, u32 *len)
{
    whandle *w = get(h, 0);
    if (!w) return FALSE;
    u32 v;
    switch (opt) {
    case WINHTTP_OPTION_CONNECT_TIMEOUT: v = (u32)w->connect_to; return give_opt(&v, 4, buf, len);
    case WINHTTP_OPTION_SEND_TIMEOUT: v = (u32)w->send_to; return give_opt(&v, 4, buf, len);
    case WINHTTP_OPTION_RECEIVE_TIMEOUT: v = (u32)w->recv_to; return give_opt(&v, 4, buf, len);
    case WINHTTP_OPTION_SECURITY_FLAGS: {
        v = w->sec_flags;
        if (w->req && http_tls_info(w->req)) v |= http_tls_info(w->req)->cipher_bits >= 128 ? 0x20000000 : 0;   /* SECURITY_FLAG_STRENGTH_STRONG */
        return give_opt(&v, 4, buf, len);
    }
    case WINHTTP_OPTION_CONTEXT_VALUE: return give_opt(&w->context, 8, buf, len);
    case WINHTTP_OPTION_REDIRECT_POLICY: v = (u32)w->redirect_policy; return give_opt(&v, 4, buf, len);
    case WINHTTP_OPTION_HTTP_PROTOCOL_USED: v = w->type == H_REQUEST && w->req && http_is_http2(w->req) ? WINHTTP_PROTOCOL_FLAG_HTTP2 : 0; return give_opt(&v, 4, buf, len);
    case WINHTTP_OPTION_URL:
        if (w->type == H_REQUEST && w->req) return give_w(http_url_string(w->req), strlen(http_url_string(w->req)), buf, len);
        break;
    case WINHTTP_OPTION_SERVER_CERT_CONTEXT: {
        const u8 *der;
        size_t dl;
        if (w->type != H_REQUEST || !w->req || http_peer_cert_der(w->req, 0, &der, &dl)) break;
        const void *cc = crypt32_ctx_new(der, dl);
        for (int i = 1; cc && !http_peer_cert_der(w->req, i, &der, &dl); i++) {        /* its issuers, for CertGetCertificateChain */
            x509 *x = x509_new(der, dl);
            if (x) crypt32_ctx_add_extra(cc, &x, 1);
            x509_delete(x);
        }
        return give_opt(&cc, 8, buf, len);
    }
    case WINHTTP_OPTION_USER_AGENT:
        return give_w(w->agent ? w->agent : "", w->agent ? strlen(w->agent) : 0, buf, len);
    }
    w32_set_error(ERROR_WINHTTP_INVALID_OPTION);
    return FALSE;
}

static BOOL WINAPI WinHttpSetTimeouts(void *h, int resolve, int connect, int send, int recv)
{
    (void)resolve;
    whandle *w = get(h, 0);
    if (!w) return FALSE;
    w->connect_to = connect; w->send_to = send; w->recv_to = recv;
    return TRUE;
}

static void *WINAPI WinHttpSetStatusCallback(void *h, status_cb cb, u32 flags, uptr reserved)
{
    (void)reserved;
    whandle *w = get(h, 0);
    if (!w) return (void *)(s64)-1;
    status_cb old = w->cb;
    w->cb = cb;
    w->cb_flags = flags;
    return (void *)old;
}

/* ---- URLs -------------------------------------------------------------------------------------- */
typedef struct {
    u32 dwStructSize; wchar *lpszScheme; u32 dwSchemeLength; int nScheme; wchar *lpszHostName; u32 dwHostNameLength;
    u16 nPort; wchar *lpszUserName; u32 dwUserNameLength; wchar *lpszPassword; u32 dwPasswordLength;
    wchar *lpszUrlPath; u32 dwUrlPathLength; wchar *lpszExtraInfo; u32 dwExtraInfoLength;
} URL_COMPONENTS_W;

static int put_part(const wchar *src, u32 n, wchar **dst, u32 *dlen)
{
    if (!*dst) { if (*dlen) { *dst = (wchar *)src; *dlen = n; } return 0; }
    if (*dlen <= n) { *dlen = n + 1; return -1; }
    memcpy(*dst, src, n * 2);
    (*dst)[n] = 0;
    *dlen = n;
    return 0;
}

static BOOL WINAPI WinHttpCrackUrl(const wchar *url, u32 ulen, u32 flags, URL_COMPONENTS_W *uc)
{
    (void)flags;
    if (!url || !uc) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    u32 n = ulen ? ulen : (u32)w_len(url);
    const wchar *p = url, *end = url + n, *s = p;
    while (s < end && *s != ':') s++;
    if (s + 2 >= end || s[1] != '/' || s[2] != '/') { w32_set_error(ERROR_WINHTTP_UNRECOGNIZED_SCHEME); return FALSE; }
    u32 sl = (u32)(s - p);
    int scheme = 0;
    if (sl == 4 && w_ieq_n(p, "http", 4)) scheme = 1;
    else if (sl == 5 && w_ieq_n(p, "https", 5)) scheme = 2;
    if (!scheme) { w32_set_error(ERROR_WINHTTP_UNRECOGNIZED_SCHEME); return FALSE; }
    const wchar *a = s + 3, *ae = a;
    while (ae < end && *ae != '/' && *ae != '?' && *ae != '#') ae++;
    const wchar *at = NULL;
    for (const wchar *q = a; q < ae; q++) if (*q == '@') at = q;
    const wchar *user = NULL, *pass = NULL;
    u32 userl = 0, passl = 0;
    if (at) {
        user = a;
        const wchar *c = a;
        while (c < at && *c != ':') c++;
        userl = (u32)(c - a);
        if (c < at) { pass = c + 1; passl = (u32)(at - c - 1); }
        a = at + 1;
    }
    const wchar *hs = a, *he = a, *port = NULL;
    if (*a == '[') { while (he < ae && *he != ']') he++; if (he < ae) he++; }
    else while (he < ae && *he != ':') he++;
    if (he < ae && *he == ':') port = he + 1;
    if (he == hs) { w32_set_error(ERROR_WINHTTP_INVALID_URL); return FALSE; }
    u32 pv = scheme == 2 ? 443 : 80;
    if (port) { pv = 0; for (const wchar *q = port; q < ae; q++) { if (*q < '0' || *q > '9') { w32_set_error(ERROR_WINHTTP_INVALID_URL); return FALSE; } pv = pv * 10 + (u32)(*q - '0'); } }
    const wchar *path = ae, *pe = ae;
    while (pe < end && *pe != '?' && *pe != '#') pe++;
    int bad = 0;
    uc->nScheme = scheme;
    uc->nPort = (u16)pv;
    bad |= put_part(p, sl, &uc->lpszScheme, &uc->dwSchemeLength);
    bad |= put_part(hs, (u32)(he - hs), &uc->lpszHostName, &uc->dwHostNameLength);
    bad |= put_part(user ? user : end, userl, &uc->lpszUserName, &uc->dwUserNameLength);
    bad |= put_part(pass ? pass : end, passl, &uc->lpszPassword, &uc->dwPasswordLength);
    bad |= put_part(path, (u32)(pe - path), &uc->lpszUrlPath, &uc->dwUrlPathLength);
    bad |= put_part(pe, (u32)(end - pe), &uc->lpszExtraInfo, &uc->dwExtraInfoLength);
    if (bad) { w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}

static BOOL WINAPI WinHttpCreateUrl(const URL_COMPONENTS_W *uc, u32 flags, wchar *out, u32 *len)
{
    (void)flags;
    if (!uc || !len) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    char t[2048];
    char *host = uc->lpszHostName ? w_to_utf8(uc->lpszHostName, uc->dwHostNameLength ? uc->dwHostNameLength : (size_t)-1) : str_dup("");
    char *path = uc->lpszUrlPath ? w_to_utf8(uc->lpszUrlPath, uc->dwUrlPathLength ? uc->dwUrlPathLength : (size_t)-1) : str_dup("");
    char *extra = uc->lpszExtraInfo ? w_to_utf8(uc->lpszExtraInfo, uc->dwExtraInfoLength ? uc->dwExtraInfoLength : (size_t)-1) : str_dup("");
    int https = uc->nScheme == 2;
    u32 port = uc->nPort;
    if ((https && port == 443) || (!https && port == 80) || !port) fmt_snprintf(t, sizeof t, "%s://%s%s%s", https ? "https" : "http", host, path, extra);
    else fmt_snprintf(t, sizeof t, "%s://%s:%u%s%s", https ? "https" : "http", host, port, path, extra);
    proc_free(host); proc_free(path); proc_free(extra);
    size_t n = strlen(t);
    if (!out || *len <= n) { *len = (u32)n + 1; w32_set_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    for (size_t i = 0; i <= n; i++) out[i] = (u8)t[i];
    *len = (u32)n;
    return TRUE;
}

static BOOL WINAPI WinHttpCheckPlatform(void) { return TRUE; }
typedef struct { BOOL fAutoDetect; wchar *lpszAutoConfigUrl, *lpszProxy, *lpszProxyBypass; } IE_PROXY;
/* text for a caller that frees it with GlobalFree */
static wchar *global_text(const char *s)
{
    typedef void *(WINAPI *alloc_fn)(u32, size_t);
    static alloc_fn f;
    if (!s) return NULL;
    if (!f) f = (alloc_fn)find_export(find_dll("kernel32.dll"), "GlobalAlloc");
    wchar *w = utf8_to_w(s, (size_t)-1), *g = w ? f(0, (w_len(w) + 1) * 2) : NULL;
    if (g) memcpy(g, w, (w_len(w) + 1) * 2);
    proc_free(w);
    return g;
}
static BOOL WINAPI WinHttpGetIEProxyConfigForCurrentUser(IE_PROXY *p)
{
    char *proxy, *bypass;
    if (!p) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(p, 0, sizeof *p);
    if (web_user_proxy(&proxy, &bypass)) { p->lpszProxy = global_text(proxy); p->lpszProxyBypass = global_text(bypass); }
    proc_free(proxy); proc_free(bypass);
    return TRUE;
}
/* the machine's own setting (netsh winhttp) does not exist here: no proxy; a program can still give one for itself */
static BOOL WINAPI WinHttpGetDefaultProxyConfiguration(PROXY_INFO *p) { if (!p) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; } memset(p, 0, sizeof *p); p->dwAccessType = 1; return TRUE; }
static BOOL WINAPI WinHttpSetDefaultProxyConfiguration(PROXY_INFO *p) { if (p && p->dwAccessType == 1) return TRUE; w32_set_error(ERROR_ACCESS_DENIED); return FALSE; }
static BOOL WINAPI WinHttpGetProxyForUrl(void *h, const wchar *url, void *opts, PROXY_INFO *p) { (void)h; (void)url; (void)opts; (void)p; w32_set_error(ERROR_WINHTTP_AUTODETECTION_FAILED); return FALSE; }
static BOOL WINAPI WinHttpDetectAutoProxyConfigUrl(u32 f, wchar **u) { (void)f; (void)u; w32_set_error(ERROR_WINHTTP_AUTODETECTION_FAILED); return FALSE; }
static BOOL WINAPI WinHttpQueryAuthSchemes(void *h, u32 *s, u32 *f, u32 *t)
{
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (!s || !f || !t) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (r->state != R_HEADERS || !web_auth_schemes(r->req, s, f, t)) { w32_set_error(4317); return FALSE; }        /* ERROR_INVALID_OPERATION */
    return TRUE;
}
static BOOL WINAPI WinHttpSetCredentials(void *h, u32 target, u32 scheme, const wchar *u, const wchar *p, void *res)
{
    (void)res;
    whandle *r = get(h, H_REQUEST);
    if (!r) return FALSE;
    if (target > 1 || !u) { w32_set_error(ERROR_INVALID_PARAMETER); return FALSE; }
    if (scheme != 1) { w32_set_error(ERROR_NOT_SUPPORTED); return FALSE; }        /* Basic only */
    web_set(target ? &r->web.puser : &r->web.user, w_to_utf8(u, (size_t)-1));
    web_set(target ? &r->web.ppass : &r->web.pass, w_to_utf8(p ? p : u"", (size_t)-1));
    return TRUE;
}

#define E(n) { #n, (void *)n }
static const export_t winhttp_exports[] = {
    E(WinHttpOpen), E(WinHttpConnect), E(WinHttpOpenRequest), E(WinHttpCloseHandle), E(WinHttpAddRequestHeaders),
    E(WinHttpSendRequest), E(WinHttpWriteData), E(WinHttpReceiveResponse), E(WinHttpQueryHeaders), E(WinHttpQueryDataAvailable),
    E(WinHttpReadData), E(WinHttpSetOption), E(WinHttpQueryOption), E(WinHttpSetTimeouts), E(WinHttpSetStatusCallback),
    E(WinHttpCrackUrl), E(WinHttpCreateUrl), E(WinHttpCheckPlatform), E(WinHttpGetIEProxyConfigForCurrentUser),
    E(WinHttpGetDefaultProxyConfiguration), E(WinHttpSetDefaultProxyConfiguration), E(WinHttpGetProxyForUrl),
    E(WinHttpDetectAutoProxyConfigUrl), E(WinHttpQueryAuthSchemes), E(WinHttpSetCredentials),
    { NULL, NULL }
};
USER_DLL(winhttp, "winhttp.dll", winhttp_exports);
