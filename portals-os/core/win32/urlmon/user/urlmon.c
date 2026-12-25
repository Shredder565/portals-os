/*
 * urlmon.c - urlmon.dll basics (part of portals.dll): URLDownloadToFileA/W and
 * URLDownloadToCacheFileA/W over net/http (HTTP and HTTPS, redirects, gzip /
 * deflate decoded like Internet Explorer's urlmon), with the IBindStatusCallback
 * calls programs use for progress: OnStartBinding, OnProgress
 * (BINDSTATUS_BEGINDOWNLOADDATA / DOWNLOADINGDATA / ENDDOWNLOADDATA; E_ABORT
 * from it cancels), OnStopBinding. "Cache" files go to the temp folder.
 */
#include "../../crypt32/user/w32int.h"
#include "../../winhttp/user/webopts.h"

#define S_OK 0
#define E_FAIL ((HRESULT)0x80004005)
#define E_ABORT ((HRESULT)0x80004004)
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)
#define INET_E_INVALID_URL ((HRESULT)0x800C0002)
#define INET_E_CANNOT_CONNECT ((HRESULT)0x800C0004)
#define INET_E_RESOURCE_NOT_FOUND ((HRESULT)0x800C0005)
#define INET_E_DOWNLOAD_FAILURE ((HRESULT)0x800C0008)
#define INET_E_CONNECTION_TIMEOUT ((HRESULT)0x800C000B)
#define INET_E_SECURITY_PROBLEM ((HRESULT)0x800C000E)
#define INET_E_CANNOT_INSTANTIATE_OBJECT ((HRESULT)0x800C0010)
#define BINDSTATUS_BEGINDOWNLOADDATA 4
#define BINDSTATUS_DOWNLOADINGDATA 5
#define BINDSTATUS_ENDDOWNLOADDATA 6

typedef struct { void **vtbl; } com_obj;
typedef HRESULT (WINAPI *on_start_fn)(void *self, u32 reserved, void *binding);
typedef HRESULT (WINAPI *on_progress_fn)(void *self, u32 progress, u32 max, u32 status, const wchar *text);
typedef HRESULT (WINAPI *on_stop_fn)(void *self, HRESULT hr, const wchar *err);

static HRESULT progress(com_obj *cb, u32 done, u32 max, u32 status, const wchar *url)
{
    if (!cb || !cb->vtbl) return S_OK;
    return ((on_progress_fn)cb->vtbl[6])(cb, done, max, status, url);   /* IUnknown(3), OnStartBinding, GetPriority, OnLowResource, OnProgress */
}

static HRESULT download(const char *url, const wchar *wurl, const wchar *path, com_obj *cb)
{
    if (!http_roots) http_roots = crypt32_roots;
    if (cb && cb->vtbl) ((on_start_fn)cb->vtbl[3])(cb, 0, NULL);
    http_req *r = http_req_new("GET", url);
    HRESULT hr = S_OK;
    HANDLE f = INVALID_HANDLE_VALUE;
    if (!r) { hr = INET_E_INVALID_URL; goto out; }
    http_opts o;
    memset(&o, 0, sizeof o);
    o.max_redirects = 10; o.decompress = 1; o.user_agent = "Mozilla/4.0 (compatible; Portals urlmon)";
    o.check_revocation = (int)web_user_setting("CertificateRevocation", 1);
    web_cfg cfg;                                 /* the user's proxy, or the environment's */
    web_req wr;
    memset(&cfg, 0, sizeof cfg);
    web_begin(&wr, &cfg, url, &o);
    int e = http_execute(r, NULL, 0, &o);
    web_end(&wr);
    if (e) {
        hr = e == HTTP_E_CERT || e == HTTP_E_TLS ? INET_E_SECURITY_PROBLEM : e == HTTP_E_RESOLVE || e == HTTP_E_CONNECT ? INET_E_CANNOT_CONNECT :
             e == HTTP_E_TIMEOUT ? INET_E_CONNECTION_TIMEOUT : e == HTTP_E_URL ? INET_E_INVALID_URL : INET_E_DOWNLOAD_FAILURE;
        if (e == HTTP_E_CERT) {
            char m[200];
            fmt_snprintf(m, sizeof m, "[urlmon] %s: server certificate refused: %s\n", url, x509_error_names[http_cert_error(r)]);
            sys_debug(m);
        }
        goto out;
    }
    int st = http_status(r);
    if (st >= 400) { hr = st == 404 || st == 410 ? INET_E_RESOURCE_NOT_FOUND : INET_E_DOWNLOAD_FAILURE; goto out; }
    s64 cl = http_header(r, "Content-Encoding", 0) ? -1 : http_content_length(r);
    f = imp_CreateFileW()(path, 0x40000000u, 0, NULL, 2, 0x80, NULL);   /* GENERIC_WRITE, CREATE_ALWAYS */
    if (f == INVALID_HANDLE_VALUE || !f) { hr = E_FAIL; goto out; }
    if (progress(cb, 0, cl > 0 ? (u32)cl : 0, BINDSTATUS_BEGINDOWNLOADDATA, wurl) == E_ABORT) { hr = E_ABORT; goto out; }
    static const u32 BUF = 32768;
    u8 *buf = proc_alloc(BUF);
    u64 total = 0;
    int n;
    while (buf && (n = http_read(r, buf, BUF)) > 0) {
        u32 w = 0;
        if (!imp_WriteFile()(f, buf, (u32)n, &w, NULL) || w != (u32)n) { hr = E_FAIL; break; }
        total += (u64)n;
        if (progress(cb, (u32)total, cl > 0 ? (u32)cl : 0, BINDSTATUS_DOWNLOADINGDATA, wurl) == E_ABORT) { hr = E_ABORT; break; }
    }
    if (!buf) hr = E_OUTOFMEMORY;
    else if (hr == S_OK && n < 0) hr = INET_E_DOWNLOAD_FAILURE;
    proc_free(buf);
    if (hr == S_OK) progress(cb, (u32)total, (u32)total, BINDSTATUS_ENDDOWNLOADDATA, wurl);
    char m[300];
    fmt_snprintf(m, sizeof m, "[urlmon] %s -> %llu bytes (HTTP %d)%s\n", http_url_string(r), (unsigned long long)total, st, hr ? " FAILED" : "");
    sys_debug(m);
out:
    if (f != INVALID_HANDLE_VALUE && f) { imp_CloseHandle()(f); if (hr != S_OK) imp_DeleteFileW()(path); }
    http_req_free(r);
    if (cb && cb->vtbl) ((on_stop_fn)cb->vtbl[7])(cb, hr, NULL);
    return hr;
}

static HRESULT WINAPI URLDownloadToFileW(void *caller, const wchar *url, const wchar *file, u32 reserved, com_obj *cb)
{
    (void)caller; (void)reserved;
    if (!url || !file) return INET_E_INVALID_URL;
    char *u = w_to_utf8(url, (size_t)-1);
    HRESULT hr = download(u, url, file, cb);
    proc_free(u);
    return hr;
}
static HRESULT WINAPI URLDownloadToFileA(void *caller, const char *url, const char *file, u32 reserved, com_obj *cb)
{
    (void)caller; (void)reserved;
    if (!url || !file) return INET_E_INVALID_URL;
    wchar *wu = utf8_to_w(url, (size_t)-1), *wf = utf8_to_w(file, (size_t)-1);
    HRESULT hr = download(url, wu, wf, cb);
    proc_free(wu); proc_free(wf);
    return hr;
}

/* the "cache": %TEMP%\<last path segment> */
static void cache_name(const char *url, wchar *out, u32 max)
{
    u32 n = imp_GetTempPathW()(max, out);
    const char *seg = url, *q = url;
    for (; *q && *q != '?' && *q != '#'; q++) if (*q == '/') seg = q + 1;
    if (seg >= q) { seg = "download.bin"; q = seg + 12; }
    for (const char *p = seg; p < q && n + 1 < max; p++) out[n++] = (*p == ':' || *p == '\\' || *p == '*' || *p == '?') ? '_' : (u8)*p;
    out[n] = 0;
}
static HRESULT WINAPI URLDownloadToCacheFileW(void *caller, const wchar *url, wchar *file, u32 cch, u32 reserved, com_obj *cb)
{
    (void)caller; (void)reserved;
    if (!url || !file || !cch) return E_FAIL;
    char *u = w_to_utf8(url, (size_t)-1);
    cache_name(u, file, cch);
    HRESULT hr = download(u, url, file, cb);
    proc_free(u);
    return hr;
}
static HRESULT WINAPI URLDownloadToCacheFileA(void *caller, const char *url, char *file, u32 cch, u32 reserved, com_obj *cb)
{
    (void)caller; (void)reserved;
    if (!url || !file || !cch) return E_FAIL;
    wchar w[260], *wu = utf8_to_w(url, (size_t)-1);
    cache_name(url, w, 260);
    HRESULT hr = download(url, wu, w, cb);
    size_t k = utf16_to_utf8(w, w_len(w), file, cch - 1);
    file[k] = 0;
    proc_free(wu);
    return hr;
}

static HRESULT WINAPI IsValidURL(void *bc, const wchar *url, u32 reserved)
{
    (void)bc; (void)reserved;
    char *u = w_to_utf8(url, (size_t)-1);
    http_url p;
    HRESULT hr = u && !http_parse_url(u, &p) ? S_OK : 1;   /* S_FALSE */
    if (hr == S_OK) http_url_free(&p);
    proc_free(u);
    return hr;
}

#define E(n) { #n, (void *)n }
static const export_t urlmon_exports[] = {
    E(URLDownloadToFileW), E(URLDownloadToFileA), E(URLDownloadToCacheFileW), E(URLDownloadToCacheFileA), E(IsValidURL),
    { NULL, NULL }
};
USER_DLL(urlmon, "urlmon.dll", urlmon_exports);
