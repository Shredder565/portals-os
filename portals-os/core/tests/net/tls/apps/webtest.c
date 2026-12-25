/*
 * webtest.c - HTTP/2, proxies, revocation, client certificates, PFX files, private keys and a Schannel server, through the
 * documented functions of WinHTTP, WinINet, crypt32, ncrypt and secur32 (mingw-w64).
 *   webtest HOST HTTP H2 H2CLIENT PROXY REVOKED-OCSP REVOKED-CRL REV-GOOD
 * (ports of the servers that run-qemu.py starts; chain.pfx, ec.pfx, server.pfx next to it in C:\PORTALS\APPS, made by mkpfx.sh)
 * RESULT webtest OK checks=N failed=0
 */
#define SECURITY_WIN32
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <aclapi.h>
#include <schannel.h>
#include <security.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* WinINet by name: its header and winhttp.h do not go together */
typedef HINTERNET (WINAPI *iopen_t)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
typedef HINTERNET (WINAPI *iurl_t)(HINTERNET, LPCWSTR, LPCWSTR, DWORD, DWORD, DWORD_PTR);
typedef BOOL (WINAPI *iset_t)(HINTERNET, DWORD, LPVOID, DWORD);
typedef BOOL (WINAPI *iquery_t)(HINTERNET, DWORD, LPVOID, LPDWORD);
typedef BOOL (WINAPI *iinfo_t)(HINTERNET, DWORD, LPVOID, LPDWORD, LPDWORD);
typedef BOOL (WINAPI *iclose_t)(HINTERNET);

static int checks, failed;
static void check(int ok, const char *what, long a, long b)
{
    checks++;
    if (!ok) { failed++; printf("  FAILED %s (%ld, %ld; 0x%lx)\n", what, a, b, (unsigned long)a); }
    fflush(stdout);
}
static const wchar_t *host;
static int port_http, port_h2, port_client, port_proxy, port_ocsp, port_crl, port_good;

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, size_t n)
{
    crc = ~crc & 0xFFFFFFFFul;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1))); }
    return ~crc & 0xFFFFFFFFul;
}

/* ---- one WinHTTP request ---- */
typedef struct { DWORD access; const wchar_t *proxy, *bypass; int h2, revocation; PCCERT_CONTEXT cert; const wchar_t *puser, *ppass; int post; } opts_t;
typedef struct { DWORD err, status, used, secure; int match; unsigned long long bytes; wchar_t session[16], peer[64]; DWORD sch, first, target; PCCERT_CONTEXT server; } res_t;
static void CALLBACK cb(HINTERNET h, DWORD_PTR ctx, DWORD st, LPVOID info, DWORD len) { (void)h; (void)len; if (st == WINHTTP_CALLBACK_STATUS_SECURE_FAILURE && ctx) ((res_t *)ctx)->secure = *(DWORD *)info; }
static HINTERNET session(const opts_t *o) { return WinHttpOpen(L"webtest/1.0", o->access, o->proxy, o->bypass, 0); }
static res_t get(HINTERNET ses, const wchar_t *h, int port, int tls, const wchar_t *path, const opts_t *o)
{
    res_t r;
    memset(&r, 0, sizeof r);
    HINTERNET s = ses ? ses : session(o), c = s ? WinHttpConnect(s, h, (INTERNET_PORT)port, 0) : NULL;
    HINTERNET q = c ? WinHttpOpenRequest(c, o->post ? L"POST" : L"GET", path, NULL, NULL, NULL, tls ? WINHTTP_FLAG_SECURE : 0) : NULL;
    if (!q) { r.err = GetLastError(); goto out; }
    WinHttpSetStatusCallback(q, cb, WINHTTP_CALLBACK_FLAG_SECURE_FAILURE, 0);
    DWORD v = 1;
    if (o->h2 && !WinHttpSetOption(q, 133, &v, 4)) check(0, "ENABLE_HTTP_PROTOCOL", (long)GetLastError(), 0);
    if (o->revocation && !WinHttpSetOption(q, WINHTTP_OPTION_ENABLE_FEATURE, &v, 4)) check(0, "ENABLE_FEATURE", (long)GetLastError(), 0);
    if (o->cert && !WinHttpSetOption(q, WINHTTP_OPTION_CLIENT_CERT_CONTEXT, (void *)o->cert, sizeof *o->cert)) check(0, "CLIENT_CERT_CONTEXT", (long)GetLastError(), 0);
    if (o->puser) WinHttpSetCredentials(q, WINHTTP_AUTH_TARGET_PROXY, WINHTTP_AUTH_SCHEME_BASIC, o->puser, o->ppass, NULL);
    static unsigned char body[100000];
    unsigned long sent = 0;
    for (int i = 0; i < o->post; i++) body[i] = (unsigned char)(i * 31 + 7);
    if (o->post) sent = crc32_update(0, body, (size_t)o->post);
    if (!WinHttpSendRequest(q, NULL, 0, o->post ? body : NULL, (DWORD)o->post, (DWORD)o->post, (DWORD_PTR)&r) || !WinHttpReceiveResponse(q, NULL)) { r.err = GetLastError(); goto out; }
    DWORD l = 4;
    WinHttpQueryHeaders(q, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &r.status, &l, NULL);
    l = 4; WinHttpQueryOption(q, 134, &r.used, &l);
    l = sizeof r.session; WinHttpQueryHeaders(q, WINHTTP_QUERY_CUSTOM, L"x-session", r.session, &l, NULL);
    l = sizeof r.peer; WinHttpQueryHeaders(q, WINHTTP_QUERY_CUSTOM, L"x-peer", r.peer, &l, NULL);
    if (r.status == 407 || r.status == 401) WinHttpQueryAuthSchemes(q, &r.sch, &r.first, &r.target);
    l = sizeof r.server;
    if (tls) WinHttpQueryOption(q, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &r.server, &l);
    wchar_t want[16] = L"";
    l = sizeof want; WinHttpQueryHeaders(q, WINHTTP_QUERY_CUSTOM, L"X-Body-CRC32", want, &l, NULL);
    unsigned long crc = 0;
    unsigned char *buf = malloc(65536);
    for (DWORD n; WinHttpReadData(q, buf, 65536, &n) ? n : (r.err = GetLastError(), 0); r.bytes += n) crc = crc32_update(crc, buf, n);
    free(buf);
    r.match = crc == (o->post ? sent : wcstoul(want, NULL, 16));
out:
    if (q) WinHttpCloseHandle(q);
    if (c) WinHttpCloseHandle(c);
    if (s && !ses) WinHttpCloseHandle(s);
    return r;
}

static HINTERNET shared;
static DWORD WINAPI eight(void *p)
{
    opts_t o = { .h2 = 1, .access = 1 };
    wchar_t path[40];
    swprintf(path, 40, L"/big?n=%d", 20000 + 7001 * (int)(INT_PTR)p);
    res_t r = get(shared, host, port_h2, 1, path, &o);
    return r.err || r.status != 200 || !r.match || r.used != 1 ? 1000 + r.err : (DWORD)_wtoi(r.session);
}
static void http2(void)
{
    opts_t plain = { .access = 1 }, h2 = { .access = 1, .h2 = 1 }, post = { .access = 1, .h2 = 1, .post = 100000 };
    res_t r = get(NULL, host, port_h2, 1, L"/", &plain);
    check(!r.err && r.status == 200 && r.used == 0, "not asked for: HTTP/1.1", (long)r.err, (long)r.used);
    shared = session(&h2);
    r = get(shared, host, port_h2, 1, L"/big?n=300000", &h2);
    check(!r.err && r.status == 200 && r.used == 1 && r.match && r.bytes == 300000, "HTTP/2 300000 bytes", (long)r.err, (long)r.bytes);
    res_t r2 = get(shared, host, port_h2, 1, L"/post", &post);
    check(!r2.err && r2.used == 1 && r2.match && r2.bytes == 100000, "HTTP/2 POST", (long)r2.err, (long)r2.bytes);
    check(r.session[0] && !wcscmp(r.session, r2.session), "one connection for both", _wtoi(r.session), _wtoi(r2.session));
    HANDLE t[8];
    int same = 0;
    for (int i = 0; i < 8; i++) t[i] = CreateThread(NULL, 0, eight, (void *)(INT_PTR)i, 0, NULL);
    WaitForMultipleObjects(8, t, TRUE, 120000);
    for (int i = 0; i < 8; i++) { DWORD e = 0; GetExitCodeThread(t[i], &e); check(e < 1000, "HTTP/2 from eight threads", (long)e, i); same += e == (DWORD)_wtoi(r.session); CloseHandle(t[i]); }
    check(same == 8, "eight streams on the same connection", same, 8);
    WinHttpCloseHandle(shared);
}

static void set_reg(int on, const wchar_t *proxy, const wchar_t *over)
{
    HKEY k;
    DWORD v = (DWORD)on;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL)) return;
    RegSetValueExW(k, L"ProxyEnable", 0, REG_DWORD, (BYTE *)&v, 4);
    if (proxy) RegSetValueExW(k, L"ProxyServer", 0, REG_SZ, (BYTE *)proxy, (DWORD)(wcslen(proxy) + 1) * 2); else RegDeleteValueW(k, L"ProxyServer");
    if (over) RegSetValueExW(k, L"ProxyOverride", 0, REG_SZ, (BYTE *)over, (DWORD)(wcslen(over) + 1) * 2); else RegDeleteValueW(k, L"ProxyOverride");
    RegCloseKey(k);
}
static iopen_t iopen; static iurl_t iurl; static iset_t iset; static iquery_t iquery; static iinfo_t iinfo; static iclose_t iclose;
static DWORD wininet(DWORD access, const wchar_t *proxy, int auth, const wchar_t *url, int h2, DWORD *used)      /* status, or 100000 + error */
{
    HINTERNET s = iopen(L"webtest", access, proxy, NULL, 0), r;
    DWORD v = 2, st = 0, l = 4;
    if (h2) iset(s, 148, &v, 4);
    if (auth) { iset(s, 43, L"portals", 7); iset(s, 44, L"secret", 6); }
    r = iurl(s, url, NULL, 0, 0x80000000, 0);
    if (!r) st = 100000 + GetLastError();
    else { iinfo(r, 19 | 0x20000000, &st, &l, NULL); if (used) { l = 4; iquery(r, 149, used, &l); } iclose(r); }
    iclose(s);
    return st;
}
/* names in .invalid exist only for the proxy */
static void proxies(void)
{
    wchar_t p[128], both[300], url[300], env[300];
    swprintf(p, 128, L"%ls:%d", host, port_proxy);
    swprintf(both, 300, L"http=%ls;https=%ls", p, p);
    swprintf(url, 300, L"http://behind.invalid:%d/hello", port_http);
    opts_t o = { .access = 3, .proxy = p }, a = { .access = 3, .proxy = both, .puser = L"portals", .ppass = L"secret" };
    res_t r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &o);
    check(r.status == 407 && r.sch == WINHTTP_AUTH_SCHEME_BASIC && r.first == WINHTTP_AUTH_SCHEME_BASIC && r.target == WINHTTP_AUTH_TARGET_PROXY, "407 and its schemes", (long)r.status, (long)r.sch);
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &a);
    check(r.status == 200 && r.match, "proxy with a password", (long)r.status, (long)r.err);
    r = get(NULL, host, port_h2, 1, L"/big?n=50000", &o);
    check(r.status == 407, "CONNECT refused: 407 to the program", (long)r.status, (long)r.err);
    a.h2 = 1;
    r = get(NULL, host, port_h2, 1, L"/big?n=50000", &a);
    check(r.status == 200 && r.match && r.used == 1, "HTTP/2 through CONNECT", (long)r.status, (long)r.err);
    opts_t d = { .access = 0 }, n = { .access = 1 }, b = { .access = 3, .proxy = p, .bypass = L"<local>;*.invalid", .puser = L"portals", .ppass = L"secret" };
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &d);
    check(r.err == ERROR_WINHTTP_NAME_NOT_RESOLVED, "no proxy by default", (long)r.err, (long)r.status);
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &b);
    check(r.err == ERROR_WINHTTP_NAME_NOT_RESOLVED, "bypass list", (long)r.err, (long)r.status);
    /* the environment */
    swprintf(env, 300, L"http://portals:s%%65cret@%ls/", p);
    SetEnvironmentVariableW(L"http_proxy", env);
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &d);
    check(r.status == 200, "http_proxy", (long)r.status, (long)r.err);
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &n);
    check(r.err == ERROR_WINHTTP_NAME_NOT_RESOLVED, "access type: no proxy", (long)r.err, (long)r.status);
    SetEnvironmentVariableW(L"NO_PROXY", L"example.org,.invalid");
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &d);
    check(r.err == ERROR_WINHTTP_NAME_NOT_RESOLVED, "NO_PROXY", (long)r.err, (long)r.status);
    SetEnvironmentVariableW(L"http_proxy", NULL); SetEnvironmentVariableW(L"NO_PROXY", NULL);
    /* the user's settings */
    set_reg(1, p, L"*.nowhere;<local>");
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie;
    check(WinHttpGetIEProxyConfigForCurrentUser(&ie) && ie.lpszProxy && !wcscmp(ie.lpszProxy, p) && ie.lpszProxyBypass, "WinHttpGetIEProxyConfigForCurrentUser", (long)GetLastError(), 0);
    if (ie.lpszProxy) GlobalFree(ie.lpszProxy);
    if (ie.lpszProxyBypass) GlobalFree(ie.lpszProxyBypass);
    r = get(NULL, L"behind.invalid", port_http, 0, L"/hello", &d);
    check(r.status == 407, "ProxyServer in the registry", (long)r.status, (long)r.err);
    DWORD st = wininet(0, NULL, 1, url, 0, NULL);
    check(st == 200, "WinINet with the user's proxy and a password", (long)st, 0);
    set_reg(0, NULL, NULL);
    st = wininet(0, NULL, 1, url, 0, NULL);
    check(st == 100000 + 12007, "WinINet after the proxy is off", (long)st, 0);
    st = wininet(3, p, 1, url, 0, NULL);
    check(st == 200, "WinINet with a proxy of its own", (long)st, 0);
}

static DWORD chain_status(PCCERT_CONTEXT c, DWORD flags, HCERTSTORE more, DWORD *policy)
{
    CERT_CHAIN_PARA para = { sizeof para };
    PCCERT_CHAIN_CONTEXT ch;
    if (!c || !CertGetCertificateChain(NULL, c, NULL, more, &para, flags, NULL, &ch)) return 0xFFFFFFFF;
    DWORD st = ch->TrustStatus.dwErrorStatus;
    CERT_CHAIN_POLICY_PARA pp = { sizeof pp, 0, NULL };
    CERT_CHAIN_POLICY_STATUS ps = { sizeof ps };
    CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, ch, &pp, &ps);
    *policy = ps.dwError;
    CertFreeCertificateChain(ch);
    return st;
}
static void revocation(void)
{
    opts_t off = { .access = 1 }, on = { .access = 1, .revocation = 1 };
    res_t r = get(NULL, host, port_ocsp, 1, L"/hello", &off), c = get(NULL, host, port_crl, 1, L"/hello", &off);
    check(r.status == 200, "revoked, not asked", (long)r.err, (long)r.secure);
    DWORD pol = 0, st = chain_status(r.server, CERT_CHAIN_REVOCATION_CHECK_END_CERT, NULL, &pol);
    check(st & CERT_TRUST_IS_REVOKED && pol == (DWORD)CRYPT_E_REVOKED, "CertGetCertificateChain: revoked (OCSP)", (long)st, (long)pol);
    st = chain_status(c.server, CERT_CHAIN_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT, NULL, &pol);
    check(st & CERT_TRUST_IS_REVOKED && pol == (DWORD)CRYPT_E_REVOKED, "CertGetCertificateChain: revoked (CRL)", (long)st, (long)pol);
    st = chain_status(c.server, 0, NULL, &pol);
    check(!(st & (CERT_TRUST_IS_REVOKED | CERT_TRUST_REVOCATION_STATUS_UNKNOWN)), "no flag, no question", (long)st, (long)pol);
    r = get(NULL, host, port_ocsp, 1, L"/hello", &on);
    check(r.err == ERROR_WINHTTP_SECURE_FAILURE && r.secure == WINHTTP_CALLBACK_STATUS_FLAG_CERT_REVOKED, "WinHTTP: revoked (OCSP)", (long)r.err, (long)r.secure);
    r = get(NULL, host, port_crl, 1, L"/hello", &on);
    check(r.err == ERROR_WINHTTP_SECURE_FAILURE && r.secure == WINHTTP_CALLBACK_STATUS_FLAG_CERT_REVOKED, "WinHTTP: revoked (CRL)", (long)r.err, (long)r.secure);
    r = get(NULL, host, port_good, 1, L"/hello", &on);
    check(r.status == 200, "WinHTTP: checked and good", (long)r.err, (long)r.secure);
    r = get(NULL, host, port_h2, 1, L"/", &on);
    check(r.status == 200, "WinHTTP: nobody to ask: let through", (long)r.err, (long)r.secure);
    wchar_t url[200];
    swprintf(url, 200, L"https://%ls:%d/hello", host, port_ocsp);
    DWORD w = wininet(1, NULL, 0, url, 0, NULL), used = 0;
    check(w == 100000 + 12170, "WinINet: ERROR_INTERNET_SEC_CERT_REVOKED", (long)w, 0);
    swprintf(url, 200, L"https://%ls:%d/big?n=1000", host, port_h2);
    w = wininet(1, NULL, 0, url, 1, &used);
    check(w == 200 && used == 2, "WinINet: HTTP/2", (long)w, (long)used);
}

/* ---- PFX, keys ---- */
static HCERTSTORE pfx(const char *name, const wchar_t *pw, DWORD flags)
{
    char path[200];
    static BYTE b[16384];
    snprintf(path, sizeof path, "C:\\PORTALS\\APPS\\%s", name);
    FILE *f = fopen(path, "rb");
    CRYPT_DATA_BLOB d = { 0, b };
    if (f) { d.cbData = (DWORD)fread(b, 1, sizeof b, f); fclose(f); }
    return PFXImportCertStore(&d, pw, flags);
}
static PCCERT_CONTEXT with_key(HCERTSTORE s) { return s ? CertFindCertificateInStore(s, X509_ASN_ENCODING, 0, CERT_FIND_HAS_PRIVATE_KEY, NULL, NULL) : NULL; }
static int sign_verify(PCCERT_CONTEXT c)         /* ECDSA P-256, checked with the certificate's own key */
{
    HCRYPTPROV_OR_NCRYPT_KEY_HANDLE h = 0;
    DWORD spec = 0, n = 0;
    BOOL own = FALSE;
    if (!c || !CryptAcquireCertificatePrivateKey(c, CRYPT_ACQUIRE_ONLY_NCRYPT_KEY_FLAG, NULL, &h, &spec, &own) || spec != CERT_NCRYPT_KEY_SPEC || !own) return 1;
    BYTE hash[32], sig[128], blob[8 + 64];
    for (int i = 0; i < 32; i++) hash[i] = (BYTE)(i * 9);
    if (NCryptSignHash(h, NULL, hash, 32, sig, sizeof sig, &n, 0) || n != 64) return 2;
    if (NCryptExportKey(h, 0, L"ECCPRIVATEBLOB", NULL, NULL, 0, &n, 0) == 0) return 3;
    NCryptFreeObject(h);
    *(DWORD *)blob = 0x31534345; *(DWORD *)(blob + 4) = 32;                       /* BCRYPT_ECDSA_PUBLIC_P256_MAGIC */
    if (c->pCertInfo->SubjectPublicKeyInfo.PublicKey.cbData != 65) return 4;
    memcpy(blob + 8, c->pCertInfo->SubjectPublicKeyInfo.PublicKey.pbData + 1, 64);
    BCRYPT_ALG_HANDLE a;
    BCRYPT_KEY_HANDLE k;
    if (BCryptOpenAlgorithmProvider(&a, L"ECDSA_P256", NULL, 0) || BCryptImportKeyPair(a, NULL, L"ECCPUBLICBLOB", &k, blob, sizeof blob, 0)) return 5;
    int r = BCryptVerifySignature(k, NULL, hash, 32, sig, 64, 0) ? 6 : 0;
    hash[0] ^= 1;
    if (!r && !BCryptVerifySignature(k, NULL, hash, 32, sig, 64, 0)) r = 7;
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(a, 0);
    return r;
}
static void keys(void)
{
    SetLastError(0);
    check(!pfx("ec.pfx", L"wrong", 0) && GetLastError() == ERROR_INVALID_PASSWORD, "PFX: wrong password", (long)GetLastError(), 0);
    HCERTSTORE f = pfx("ec.pfx", L"p@ss w0rd", 0x8000);                             /* PKCS12_NO_PERSIST_KEY */
    PCCERT_CONTEXT c = with_key(f);
    DWORD n = 0;
    check(c != NULL && sign_verify(c) == 0, "PFX: a key for this process only", sign_verify(c), (long)GetLastError());
    check(c && !CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, NULL, &n), "it has no container", (long)n, 0);
    wchar_t nm[64] = L"";
    if (c) CertGetNameStringW(c, CERT_NAME_FRIENDLY_DISPLAY_TYPE, 0, NULL, nm, 64);
    check(!wcscmp(nm, L"Client EC"), "friendly name", (long)wcslen(nm), 0);
    CertFreeCertificateContext(c); CertCloseStore(f, 0);
    f = pfx("ec.pfx", L"p@ss w0rd", CRYPT_EXPORTABLE);
    c = with_key(f);
    BYTE info[600];
    n = sizeof info;
    check(c && CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, info, &n), "PFX: a stored key", (long)GetLastError(), 0);
    HCERTSTORE my = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    check(c && CertAddCertificateContextToStore(my, c, CERT_STORE_ADD_REPLACE_EXISTING, NULL), "into MY", (long)GetLastError(), 0);
    CertCloseStore(my, 0); CertFreeCertificateContext(c); CertCloseStore(f, 0);
    my = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    c = CertFindCertificateInStore(my, X509_ASN_ENCODING, 0, CERT_FIND_HAS_PRIVATE_KEY, NULL, NULL);
    check(sign_verify(c) == 0, "MY, opened again: the key signs", sign_verify(c), (long)GetLastError());
    n = sizeof info;
    if (c && CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, info, &n)) {
        /* who may read the file: two entries, SYSTEM and this user; nothing inherited */
        const wchar_t *name = ((CRYPT_KEY_PROV_INFO *)info)->pwszContainerName;
        wchar_t path[400], app[260];
        GetEnvironmentVariableW(L"APPDATA", app, 260);
        swprintf(path, 400, L"%ls\\Microsoft\\Crypto\\Keys\\%ls", app, name);
        PACL acl = NULL;
        PSECURITY_DESCRIPTOR sd = NULL;
        DWORD e = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &acl, NULL, &sd);
        HANDLE tok;
        BYTE user[200], sys[SECURITY_MAX_SID_SIZE];
        DWORD ul = sizeof user, sl = sizeof sys;
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok);
        GetTokenInformation(tok, TokenUser, user, ul, &ul);
        CreateWellKnownSid(WinLocalSystemSid, NULL, sys, &sl);
        int ok = !e && acl && acl->AceCount == 2;
        for (DWORD i = 0; ok && i < acl->AceCount; i++) {
            ACCESS_ALLOWED_ACE *a;
            GetAce(acl, i, (void **)&a);
            ok = a->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && (EqualSid(&a->SidStart, sys) || EqualSid(&a->SidStart, ((TOKEN_USER *)user)->User.Sid));
        }
        check(ok, "the key file is for its owner (and SYSTEM) only", (long)e, acl ? acl->AceCount : -1);
        CloseHandle(tok);
        if (sd) LocalFree(sd);
        DeleteFileW(path);
        check(sign_verify(c) == 1, "the key file is gone: no key", sign_verify(c), 0);
    } else check(0, "CERT_KEY_PROV_INFO_PROP_ID in MY", (long)GetLastError(), 0);
    if (c) CertDeleteCertificateFromStore(c);
    CertCloseStore(my, 0);
}
static void client_cert(void)
{
    opts_t o = { .access = 1, .h2 = 1 };
    res_t r = get(NULL, host, port_client, 1, L"/big?n=5000", &o);
    check(r.err == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED, "the server wants a certificate", (long)r.err, (long)r.status);
    HCERTSTORE f = pfx("chain.pfx", L"secret", 0x8000);
    PCCERT_CONTEXT c = with_key(f);
    wchar_t cn[64] = L"?";
    if (c) CertGetNameStringW(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, cn, 64);
    o.cert = c;
    r = get(NULL, host, port_client, 1, L"/big?n=5000", &o);
    check(r.status == 200 && r.match && !wcscmp(r.peer, cn), "client certificate in WinHTTP", (long)r.err, (long)r.status);
    if (c) CertFreeCertificateContext(c);
    if (f) CertCloseStore(f, 0);
}

/* ---- Schannel on both sides, over memory ---- */
static SECURITY_STATUS cred(CredHandle *h, int server, PCCERT_CONTEXT c, DWORD protocols)
{
    SCHANNEL_CRED sc = { .dwVersion = SCHANNEL_CRED_VERSION, .cCreds = c ? 1 : 0, .paCred = &c, .grbitEnabledProtocols = protocols };
    if (!server) sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS;
    TimeStamp ts;
    return AcquireCredentialsHandleW(NULL, (wchar_t *)UNISP_NAME_W, server ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, h, &ts);
}
static const wchar_t *srv_name = L"portals-tls.example";
/* the handshake, the client's and the server's bytes in turn; cut: the server gets them in small pieces */
static SECURITY_STATUS shake(CredHandle *cc, CredHandle *sc, CtxtHandle *cx, CtxtHandle *sx, int mutual, int cut)
{
    static BYTE to_s[65536], to_c[65536];
    DWORD ns = 0, nc = 0, attrs;
    int cinit = 0, sinit = 0;
    SECURITY_STATUS cs = SEC_I_CONTINUE_NEEDED, ss = SEC_I_CONTINUE_NEEDED;
    static BYTE alpn[] = { 18, 0, 0, 0, 2, 0, 0, 0, 12, 0, 2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
    TimeStamp ts;
    for (int round = 0; round < 400 && (cs != SEC_E_OK || ss != SEC_E_OK || ns || nc); round++) {
        BYTE out[32768];
        if (!cinit || nc) {
            SecBuffer ib[3] = { { nc, SECBUFFER_TOKEN, to_c }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL } }, ob[1] = { { sizeof out, SECBUFFER_TOKEN, out } }, ab[1] = { { sizeof alpn, 18, alpn } };
            SecBufferDesc in = { SECBUFFER_VERSION, 2, ib }, od = { SECBUFFER_VERSION, 1, ob }, ad = { SECBUFFER_VERSION, 1, ab };
            if (cs == SEC_E_OK) {                          /* tickets after the handshake */
                SecBuffer db[4] = { { nc, SECBUFFER_DATA, to_c }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL } };
                SecBufferDesc dd = { SECBUFFER_VERSION, 4, db };
                SECURITY_STATUS e = DecryptMessage(cx, &dd, 0, NULL);
                if (e != SEC_E_OK) return e;
                DWORD left = db[3].BufferType == SECBUFFER_EXTRA ? db[3].cbBuffer : 0;
                memmove(to_c, to_c + nc - left, left); nc = left;
                continue;
            }
            cs = InitializeSecurityContextW(cc, cinit ? cx : NULL, (wchar_t *)srv_name, ISC_REQ_CONFIDENTIALITY | ISC_REQ_STREAM, 0, 0, cinit ? &in : &ad, 0, cx, &od, &attrs, &ts);
            if (cs < 0) return cs;
            if (cinit) { DWORD left = ib[1].BufferType == SECBUFFER_EXTRA ? ib[1].cbBuffer : 0; memmove(to_c, to_c + nc - left, left); nc = left; }
            cinit = 1;
            memcpy(to_s + ns, out, ob[0].cbBuffer); ns += ob[0].cbBuffer;
        }
        for (DWORD given = cut ? 5 : ns; ns && ss != SEC_E_OK; given += 97) {
            if (given > ns) given = ns;
            SecBuffer ib[3] = { { given, SECBUFFER_TOKEN, to_s }, { 0, SECBUFFER_EMPTY, NULL }, { sizeof alpn, 18, alpn } }, ob[1] = { { sizeof out, SECBUFFER_TOKEN, out } };
            SecBufferDesc in = { SECBUFFER_VERSION, 3, ib }, od = { SECBUFFER_VERSION, 1, ob };
            SECURITY_STATUS e = AcceptSecurityContext(sc, sinit ? sx : NULL, &in, ASC_REQ_CONFIDENTIALITY | ASC_REQ_STREAM | (mutual ? ASC_REQ_MUTUAL_AUTH : 0), 0, sx, &od, &attrs, &ts);
            if (e == SEC_E_INCOMPLETE_MESSAGE) { if (given == ns) break; continue; }
            if (e < 0) return e;
            sinit = 1; ss = e;
            DWORD left = ns - given + (ib[1].BufferType == SECBUFFER_EXTRA ? ib[1].cbBuffer : 0);
            memmove(to_s, to_s + ns - left, left); ns = left;
            memcpy(to_c + nc, out, ob[0].cbBuffer); nc += ob[0].cbBuffer;
            if (cut) given = 0;
        }
    }
    return cs ? cs : ss;
}
static int talk(CtxtHandle *from, CtxtHandle *to, DWORD n)
{
    SecPkgContext_StreamSizes z;
    if (QueryContextAttributesW(from, SECPKG_ATTR_STREAM_SIZES, &z)) return 1;
    BYTE *b = malloc(z.cbHeader + n + z.cbTrailer);
    for (DWORD i = 0; i < n; i++) b[z.cbHeader + i] = (BYTE)(i * 7);
    SecBuffer e[4] = { { z.cbHeader, SECBUFFER_STREAM_HEADER, b }, { n, SECBUFFER_DATA, b + z.cbHeader }, { z.cbTrailer, SECBUFFER_STREAM_TRAILER, b + z.cbHeader + n }, { 0, SECBUFFER_EMPTY, NULL } };
    SecBufferDesc ed = { SECBUFFER_VERSION, 4, e };
    if (EncryptMessage(from, 0, &ed, 0)) return 2;
    SecBuffer d[4] = { { e[0].cbBuffer + n + e[2].cbBuffer, SECBUFFER_DATA, b }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL } };
    SecBufferDesc dd = { SECBUFFER_VERSION, 4, d };
    if (DecryptMessage(to, &dd, 0, NULL)) return 3;
    int r = d[1].cbBuffer != n;
    for (DWORD i = 0; !r && i < n; i++) r = ((BYTE *)d[1].pvBuffer)[i] != (BYTE)(i * 7) ? 4 : 0;
    free(b);
    return r;
}
static void schannel_server(void)
{
    HCERTSTORE fs = pfx("server.pfx", L"secret", 0x8000), fc = pfx("chain.pfx", L"secret", 0x8000);
    PCCERT_CONTEXT server = with_key(fs), client = with_key(fc), bare = server ? CertCreateCertificateContext(X509_ASN_ENCODING, server->pbCertEncoded, server->cbCertEncoded) : NULL;
    CredHandle sc, cc, x;
    check(cred(&x, 1, bare, 0) == SEC_E_UNKNOWN_CREDENTIALS, "a certificate without its key", 0, 0);
    for (int v = 0; v < 2; v++) {
        SECURITY_STATUS e = cred(&sc, 1, server, v ? SP_PROT_TLS1_3_SERVER : SP_PROT_TLS1_2_SERVER);
        check(e == SEC_E_OK, "server credentials", e, v);
        if (e) return;
        cred(&cc, 0, NULL, 0);
        for (int i = 0; i < 3; i++) {                  /* the second time with a ticket (see the log), the third in small pieces */
            CtxtHandle cx, sx;
            e = shake(&cc, &sc, &cx, &sx, 0, i == 2);
            check(e == SEC_E_OK, "Schannel client and server", e, v * 10 + i);
            if (e) continue;
            int t1 = talk(&cx, &sx, 16384), t2 = talk(&sx, &cx, 5000);
            check(!t1 && !t2, "data both ways", t1, t2);
            SecPkgContext_ConnectionInfo ci;
            QueryContextAttributesW(&sx, SECPKG_ATTR_CONNECTION_INFO, &ci);
            check(ci.dwProtocol == (v ? SP_PROT_TLS1_3_SERVER : SP_PROT_TLS1_2_SERVER), "protocol", (long)ci.dwProtocol, v);
            BYTE ap[300] = { 0 };
            QueryContextAttributesW(&sx, 35, ap);
            check(ap[0] == 1 && ap[8] == 2 && !memcmp(ap + 9, "h2", 2), "ALPN", ap[0], ap[8]);
            DeleteSecurityContext(&cx); DeleteSecurityContext(&sx);
        }
        FreeCredentialsHandle(&cc);
        for (int with = 0; with < 2; with++) {         /* the client's certificate */
            CtxtHandle cx, sx;
            check(cred(&cc, 0, with ? client : NULL, 0) == SEC_E_OK, "client credentials", with, v);
            e = shake(&cc, &sc, &cx, &sx, 1, 0);
            check(e == SEC_E_OK, "mutual authentication", e, with);
            if (!e) {
                PCCERT_CONTEXT peer = NULL;
                SECURITY_STATUS q = QueryContextAttributesW(&sx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &peer);
                check(with ? q == SEC_E_OK && peer && CertCompareCertificate(X509_ASN_ENCODING, peer->pCertInfo, client->pCertInfo) : q == SEC_E_NO_CREDENTIALS, "the client's certificate at the server", q, with);
                if (peer) CertFreeCertificateContext(peer);
                check(!talk(&cx, &sx, 100), "data", v, with);
                DeleteSecurityContext(&cx); DeleteSecurityContext(&sx);
            }
            FreeCredentialsHandle(&cc);
        }
        FreeCredentialsHandle(&sc);
    }
    if (bare) CertFreeCertificateContext(bare);
    CertFreeCertificateContext(server); CertFreeCertificateContext(client);
    CertCloseStore(fs, 0); CertCloseStore(fc, 0);
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 9) { printf("usage: webtest HOST HTTP H2 H2CLIENT PROXY REVOKED-OCSP REVOKED-CRL REV-GOOD\n"); return 2; }
    host = argv[1];
    int *p[7] = { &port_http, &port_h2, &port_client, &port_proxy, &port_ocsp, &port_crl, &port_good };
    for (int i = 0; i < 7; i++) *p[i] = _wtoi(argv[2 + i]);
    HMODULE w = LoadLibraryW(L"wininet.dll");
    iopen = (iopen_t)(void *)GetProcAddress(w, "InternetOpenW"); iurl = (iurl_t)(void *)GetProcAddress(w, "InternetOpenUrlW");
    iset = (iset_t)(void *)GetProcAddress(w, "InternetSetOptionW"); iquery = (iquery_t)(void *)GetProcAddress(w, "InternetQueryOptionW");
    iinfo = (iinfo_t)(void *)GetProcAddress(w, "HttpQueryInfoW"); iclose = (iclose_t)(void *)GetProcAddress(w, "InternetCloseHandle");
    static const struct { const char *name; void (*fn)(void); } part[] = { { "HTTP/2", http2 }, { "proxies", proxies }, { "revocation", revocation }, { "PFX and keys", keys }, { "client certificates", client_cert }, { "Schannel server", schannel_server } };
    for (int i = 0; i < 6; i++) { int c0 = checks, f0 = failed; printf("webtest: %s\n", part[i].name); fflush(stdout); part[i].fn(); printf("webtest: %s: %d checks, %d failed\n", part[i].name, checks - c0, failed - f0); fflush(stdout); }
    printf("RESULT webtest %s checks=%d failed=%d\n", failed ? "FAIL" : "OK", checks, failed);
    return failed != 0;
}
