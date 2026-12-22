/*
 * tlsget.c - a WinHTTP program (mingw-w64, -lwinhttp): fetch a URL and check it.
 *   tlsget [-async] [-gzip] [-ignore] [-noredirect] [-post N] URL
 * Prints one line:
 *   RESULT tlsget OK status=200 bytes=N crc=XXXXXXXX match=1 redirects... url=FINAL proto=...
 *   RESULT tlsget FAIL error=12175 secure=0x00000008 (where it failed)
 * match=1: the CRC-32 of the (decoded) body equals the server's X-Body-CRC32 header.
 * -async uses WINHTTP_FLAG_ASYNC and the status callback; -gzip asks for
 * WINHTTP_DECOMPRESSION_FLAG_ALL; -ignore sets SECURITY_FLAG_IGNORE_ALL_CERT_ERRORS.
 */
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, size_t n)
{
    crc = ~crc & 0xFFFFFFFFul;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1))); }
    return ~crc & 0xFFFFFFFFul;
}

static DWORD secure_flags;
static HANDLE done_ev;
static volatile DWORD async_status, async_error, async_avail;
static unsigned char buf[65536];

static void CALLBACK cb(HINTERNET h, DWORD_PTR ctx, DWORD status, LPVOID info, DWORD len)
{
    (void)h; (void)ctx;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_SECURE_FAILURE: secure_flags = *(DWORD *)info; return;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: async_error = ((WINHTTP_ASYNC_RESULT *)info)->dwError; break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE: async_avail = *(DWORD *)info; break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE: async_avail = len; break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE: case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
    case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE: break;
    default: return;
    }
    async_status = status;
    SetEvent(done_ev);
}

static int fail(const char *where, DWORD e)
{
    printf("RESULT tlsget FAIL error=%lu secure=0x%08lx (%s)\n", e, secure_flags, where);
    return 1;
}

/* async: start, then wait for the callback */
static int wait_cb(BOOL started, const char *where)
{
    if (!started) return fail(where, GetLastError());
    if (WaitForSingleObject(done_ev, 120000) != WAIT_OBJECT_0) return fail("callback timeout", 0);
    if (async_status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) return fail(where, async_error);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    int async = 0, gzip = 0, ignore = 0, noredir = 0, post = 0;
    const wchar_t *url = NULL;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"-async")) async = 1;
        else if (!wcscmp(argv[i], L"-gzip")) gzip = 1;
        else if (!wcscmp(argv[i], L"-ignore")) ignore = 1;
        else if (!wcscmp(argv[i], L"-noredirect")) noredir = 1;
        else if (!wcscmp(argv[i], L"-post") && i + 1 < argc) post = _wtoi(argv[++i]);
        else url = argv[i];
    }
    if (!url) { printf("usage: tlsget [-async] [-gzip] [-ignore] [-noredirect] [-post N] URL\n"); return 2; }
    URL_COMPONENTS uc = { sizeof uc };
    wchar_t host[256], path[2048];
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 2048;
    uc.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return fail("WinHttpCrackUrl", GetLastError());
    if (uc.dwExtraInfoLength && uc.lpszExtraInfo) wcsncat(path, uc.lpszExtraInfo, uc.dwExtraInfoLength);
    done_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HINTERNET s = WinHttpOpen(L"Portals-tlsget/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, async ? WINHTTP_FLAG_ASYNC : 0);
    if (!s) return fail("WinHttpOpen", GetLastError());
    WinHttpSetStatusCallback(s, cb, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_SECURE_FAILURE, 0);
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    if (!c) return fail("WinHttpConnect", GetLastError());
    HINTERNET r = WinHttpOpenRequest(c, post ? L"POST" : L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!r) return fail("WinHttpOpenRequest", GetLastError());
    if (gzip) { DWORD d = WINHTTP_DECOMPRESSION_FLAG_ALL; WinHttpSetOption(r, WINHTTP_OPTION_DECOMPRESSION, &d, sizeof d); }
    if (ignore) {
        DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(r, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof f);
    }
    if (noredir) { DWORD p = WINHTTP_OPTION_REDIRECT_POLICY_NEVER; WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &p, sizeof p); }
    unsigned char *body = NULL;
    unsigned long post_crc = 0;
    if (post) {
        body = malloc((size_t)post);
        for (int i = 0; i < post; i++) body[i] = (unsigned char)(i * 31 + 7);
        post_crc = crc32_update(0, body, (size_t)post);
    }
    WinHttpAddRequestHeaders(r, L"X-Portals-Test: tlsget", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
    /* the body in two parts: SendRequest with the first half, WriteData with the rest */
    DWORD first = post / 2;
    if (async) {
        if (wait_cb(WinHttpSendRequest(r, NULL, 0, body, first, (DWORD)post, 1), "WinHttpSendRequest")) return 1;
        if (post > (int)first) { DWORD w; if (wait_cb(WinHttpWriteData(r, body + first, (DWORD)post - first, &w), "WinHttpWriteData")) return 1; }
        if (wait_cb(WinHttpReceiveResponse(r, NULL), "WinHttpReceiveResponse")) return 1;
    } else {
        if (!WinHttpSendRequest(r, NULL, 0, body, first, (DWORD)post, 1)) return fail("WinHttpSendRequest", GetLastError());
        DWORD w;
        if (post > (int)first && !WinHttpWriteData(r, body + first, (DWORD)post - first, &w)) return fail("WinHttpWriteData", GetLastError());
        if (!WinHttpReceiveResponse(r, NULL)) return fail("WinHttpReceiveResponse", GetLastError());
    }
    DWORD status = 0, sl = sizeof status;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl, WINHTTP_NO_HEADER_INDEX);
    wchar_t hcrc[32] = L"", ctype[64] = L"", enc[32] = L"-";
    DWORD hl = sizeof hcrc;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_CUSTOM, L"X-Body-CRC32", hcrc, &hl, WINHTTP_NO_HEADER_INDEX);
    hl = sizeof ctype;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ctype, &hl, WINHTTP_NO_HEADER_INDEX);
    hl = sizeof enc;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_ENCODING, WINHTTP_HEADER_NAME_BY_INDEX, enc, &hl, WINHTTP_NO_HEADER_INDEX);
    DWORD rawlen = 0;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &rawlen, WINHTTP_NO_HEADER_INDEX);
    unsigned long crc = 0;
    unsigned long long total = 0;
    for (;;) {
        DWORD avail = 0, got = 0;
        if (async) {
            if (wait_cb(WinHttpQueryDataAvailable(r, NULL), "WinHttpQueryDataAvailable")) return 1;
            avail = async_avail;
            if (!avail) break;
            if (avail > sizeof buf) avail = sizeof buf;
            if (wait_cb(WinHttpReadData(r, buf, avail, NULL), "WinHttpReadData")) return 1;
            got = async_avail;
        } else {
            if (!WinHttpQueryDataAvailable(r, &avail)) return fail("WinHttpQueryDataAvailable", GetLastError());
            if (!avail) break;
            if (avail > sizeof buf) avail = sizeof buf;
            if (!WinHttpReadData(r, buf, avail, &got)) return fail("WinHttpReadData", GetLastError());
        }
        if (!got) break;
        crc = crc32_update(crc, buf, got);
        total += got;
    }
    wchar_t final[2048] = L"";
    DWORD fl = sizeof final;
    WinHttpQueryOption(r, WINHTTP_OPTION_URL, final, &fl);
    PCCERT_CONTEXT cert = NULL;
    DWORD cl = sizeof cert;
    char issuer[128] = "-";
    if (uc.nScheme == INTERNET_SCHEME_HTTPS && WinHttpQueryOption(r, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &cl) && cert) {
        CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, CERT_NAME_ISSUER_FLAG, NULL, issuer, sizeof issuer);
        for (char *p = issuer; *p; p++) if (*p == ' ') *p = '_';
        CertFreeCertificateContext(cert);
    }
    char hc[32];
    WideCharToMultiByte(CP_UTF8, 0, hcrc, -1, hc, sizeof hc, NULL, NULL);
    int match = post ? (crc == post_crc) : (hc[0] && strtoul(hc, NULL, 16) == crc);
    printf("RESULT tlsget OK status=%lu bytes=%llu crc=%08lx match=%d encoding=%ls rawheaders=%lu issuer=%s url=%ls%s\n",
           status, total, crc, match, enc, rawlen, issuer, final, async ? " mode=async" : "");
    WinHttpCloseHandle(r);
    WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return match ? 0 : 3;
}
