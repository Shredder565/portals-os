/*
 * inetget.c - a WinINet program (mingw-w64, -lwininet):
 *   inetget [-decode] URL                 InternetOpenUrlW, HttpQueryInfoW, InternetReadFile
 *   inetget -post N https://host:port/path   InternetConnectA, HttpOpenRequestA, HttpSendRequestA
 * Prints "RESULT inetget OK status=200 bytes=N crc=X match=1 ..." or "RESULT inetget FAIL error=N (where)".
 */
#include <windows.h>
#include <wininet.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, size_t n)
{
    crc = ~crc & 0xFFFFFFFFul;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1))); }
    return ~crc & 0xFFFFFFFFul;
}
static int fail(const char *where, DWORD e) { printf("RESULT inetget FAIL error=%lu (%s)\n", e, where); return 1; }

static int read_all(HINTERNET r, unsigned long *crc, unsigned long long *total)
{
    static unsigned char buf[50000];
    *crc = 0; *total = 0;
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!InternetQueryDataAvailable(r, &avail, 0, 0)) return fail("InternetQueryDataAvailable", GetLastError());
        if (!InternetReadFile(r, buf, sizeof buf, &got)) return fail("InternetReadFile", GetLastError());
        if (!got) return 0;
        *crc = crc32_update(*crc, buf, got);
        *total += got;
    }
}

int main(int argc, char **argv)
{
    int decode = 0, post = 0;
    const char *url = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-decode")) decode = 1;
        else if (!strcmp(argv[i], "-post") && i + 1 < argc) post = atoi(argv[++i]);
        else url = argv[i];
    }
    if (!url) { printf("usage: inetget [-decode] URL | -post N URL\n"); return 2; }
    HINTERNET s = InternetOpenA("Portals-inetget/1.0", INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!s) return fail("InternetOpen", GetLastError());
    if (decode) { BOOL t = TRUE; InternetSetOptionA(s, INTERNET_OPTION_HTTP_DECODING, &t, sizeof t); }
    HINTERNET r;
    unsigned long body_crc = 0;
    if (!post) {
        wchar_t wurl[1024];
        MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024);
        r = InternetOpenUrlW(s, wurl, L"X-Portals-Test: inetget\r\n", (DWORD)-1, INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
        if (!r) return fail("InternetOpenUrlW", GetLastError());
    } else {
        URL_COMPONENTSA uc = { sizeof uc };
        char host[256], path[1024];
        uc.lpszHostName = host; uc.dwHostNameLength = sizeof host;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = sizeof path;
        if (!InternetCrackUrlA(url, 0, 0, &uc)) return fail("InternetCrackUrlA", GetLastError());
        HINTERNET c = InternetConnectA(s, host, uc.nPort, NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
        if (!c) return fail("InternetConnectA", GetLastError());
        r = HttpOpenRequestA(c, "POST", path, NULL, NULL, NULL, (uc.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_FLAG_SECURE : 0) | INTERNET_FLAG_RELOAD, 0);
        if (!r) return fail("HttpOpenRequestA", GetLastError());
        unsigned char *b = malloc((size_t)post);
        for (int i = 0; i < post; i++) b[i] = (unsigned char)(i ^ (i >> 7));
        body_crc = crc32_update(0, b, (size_t)post);
        const char *hd = "Content-Type: application/octet-stream\r\n";
        if (!HttpSendRequestA(r, hd, (DWORD)strlen(hd), b, (DWORD)post)) return fail("HttpSendRequestA", GetLastError());
        free(b);
    }
    DWORD status = 0, sl = sizeof status;
    if (!HttpQueryInfoW(r, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &sl, NULL)) return fail("HttpQueryInfo status", GetLastError());
    char hcrc[64] = "X-Body-CRC32";                    /* HTTP_QUERY_CUSTOM: the name goes in the buffer */
    DWORD hl = sizeof hcrc;
    if (!post && !HttpQueryInfoA(r, HTTP_QUERY_CUSTOM, hcrc, &hl, NULL)) hcrc[0] = 0;
    wchar_t raw[4096];
    DWORD rl = sizeof raw;
    HttpQueryInfoW(r, HTTP_QUERY_RAW_HEADERS_CRLF, raw, &rl, NULL);
    unsigned long crc;
    unsigned long long total;
    if (read_all(r, &crc, &total)) return 1;
    int match = post ? crc == body_crc && total == (unsigned long long)post : hcrc[0] && strtoul(hcrc, NULL, 16) == crc;
    printf("RESULT inetget OK status=%lu bytes=%llu crc=%08lx match=%d rawheaders=%lu%s\n", status, total, crc, match, rl / 2,
           post ? " (POST echoed)" : "");
    InternetCloseHandle(r);
    InternetCloseHandle(s);
    return match ? 0 : 3;
}
