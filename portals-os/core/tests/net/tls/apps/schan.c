/*
 * schan.c - a classic Schannel client (mingw-w64, -lsecur32 -lcrypt32 -lws2_32),
 * the loop of Microsoft's "WebClient" sample: Winsock connect, AcquireCredentialsHandle
 * (UNISP_NAME, SCHANNEL_CRED), the InitializeSecurityContext token loop with
 * SEC_E_INCOMPLETE_MESSAGE and SECBUFFER_EXTRA, QueryContextAttributes (stream sizes,
 * connection info, remote certificate, ALPN), EncryptMessage of an HTTP request,
 * DecryptMessage until the server closes, then ApplyControlToken(SCHANNEL_SHUTDOWN)
 * and the close_notify.
 *   schan HOST PORT PATH [-manual] [-tls12|-tls13] [-alpn]
 * -manual: SCH_CRED_MANUAL_CRED_VALIDATION, then CertGetCertificateChain +
 * CertVerifyCertificateChainPolicy(SSL, HOST) by hand.
 * Prints "RESULT schan OK proto=TLS1.3 cipher=... bytes=N crc=X ..." or
 * "RESULT schan FAIL status=0x...".
 */
#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#include <schannel.h>
#include <security.h>
#include <sspi.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifndef SECPKG_ATTR_APPLICATION_PROTOCOL
#define SECPKG_ATTR_APPLICATION_PROTOCOL 35
#endif

static unsigned long crc32_update(unsigned long crc, const unsigned char *p, size_t n)
{
    crc = ~crc & 0xFFFFFFFFul;
    while (n--) { crc ^= *p++; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1))); }
    return ~crc & 0xFFFFFFFFul;
}
static int fail(const char *where, unsigned long st) { printf("RESULT schan FAIL status=0x%08lx (%s)\n", st, where); return 1; }

static int send_all(SOCKET s, const void *p, int n)
{
    const char *b = p;
    while (n > 0) { int w = send(s, b, n, 0); if (w <= 0) return -1; b += w; n -= w; }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) { printf("usage: schan HOST PORT PATH [-manual] [-tls12|-tls13] [-alpn]\n"); return 2; }
    const char *host = argv[1], *port = argv[2], *path = argv[3];
    int manual = 0, alpn = 0;
    DWORD protocols = 0;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "-manual")) manual = 1;
        else if (!strcmp(argv[i], "-tls12")) protocols = SP_PROT_TLS1_2_CLIENT;
        else if (!strcmp(argv[i], "-tls13")) protocols = SP_PROT_TLS1_3_CLIENT;
        else if (!strcmp(argv[i], "-alpn")) alpn = 1;
    }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    struct addrinfo hints = { 0 }, *ai;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &ai)) return fail("getaddrinfo", WSAGetLastError());
    SOCKET s = socket(ai->ai_family, SOCK_STREAM, 0);
    if (connect(s, ai->ai_addr, (int)ai->ai_addrlen)) return fail("connect", WSAGetLastError());
    freeaddrinfo(ai);

    PSecurityFunctionTableW sspi = InitSecurityInterfaceW();
    SCHANNEL_CRED sc = { 0 };
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.grbitEnabledProtocols = protocols;
    sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | (manual ? SCH_CRED_MANUAL_CRED_VALIDATION : SCH_CRED_AUTO_CRED_VALIDATION);
    CredHandle cred;
    TimeStamp exp;
    SECURITY_STATUS st = sspi->AcquireCredentialsHandleW(NULL, (SEC_WCHAR *)UNISP_NAME_W, SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, &cred, &exp);
    if (st != SEC_E_OK) return fail("AcquireCredentialsHandle", (unsigned long)st);
    wchar_t whost[256];
    MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 256);
    DWORD req = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_RET_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM, attrs;
    CtxtHandle ctx;
    /* ALPN "http/1.1" in the first call (SEC_APPLICATION_PROTOCOLS) */
    unsigned char alpnbuf[64];
    SecBuffer first_in[1];
    SecBufferDesc first_desc = { SECBUFFER_VERSION, 1, first_in };
    if (alpn) {
        unsigned char *p = alpnbuf;
        const char *proto = "http/1.1";
        unsigned short ll = (unsigned short)(1 + strlen(proto));
        unsigned long total = 4 + 2 + ll;
        memcpy(p, &total, 4); p += 4;               /* ProtocolListsSize: the bytes after it */
        unsigned long ext = 2; memcpy(p, &ext, 4); p += 4;   /* SecApplicationProtocolNegotiationExt_ALPN */
        memcpy(p, &ll, 2); p += 2;
        *p++ = (unsigned char)strlen(proto); memcpy(p, proto, strlen(proto)); p += strlen(proto);
        first_in[0].BufferType = SECBUFFER_APPLICATION_PROTOCOLS; first_in[0].pvBuffer = alpnbuf; first_in[0].cbBuffer = (unsigned long)(p - alpnbuf);
    }
    SecBuffer ob[1] = { { 0, SECBUFFER_TOKEN, NULL } };
    SecBufferDesc od = { SECBUFFER_VERSION, 1, ob };
    st = sspi->InitializeSecurityContextW(&cred, NULL, whost, req, 0, 0, alpn ? &first_desc : NULL, 0, &ctx, &od, &attrs, &exp);
    if (st != SEC_I_CONTINUE_NEEDED) return fail("InitializeSecurityContext (1)", (unsigned long)st);
    if (ob[0].cbBuffer && send_all(s, ob[0].pvBuffer, (int)ob[0].cbBuffer)) return fail("send", 0);
    sspi->FreeContextBuffer(ob[0].pvBuffer);
    /* the token loop */
    static char io[65536];
    int have = 0, rounds = 0, incomplete = 0;
    for (;;) {
        if (have == 0 || st == SEC_E_INCOMPLETE_MESSAGE) {
            int n = recv(s, io + have, (int)sizeof io - have, 0);
            if (n <= 0) return fail("recv during handshake", (unsigned long)WSAGetLastError());
            have += n;
        }
        SecBuffer ib[2] = { { (unsigned long)have, SECBUFFER_TOKEN, io }, { 0, SECBUFFER_EMPTY, NULL } };
        SecBufferDesc id = { SECBUFFER_VERSION, 2, ib };
        ob[0].BufferType = SECBUFFER_TOKEN; ob[0].pvBuffer = NULL; ob[0].cbBuffer = 0;
        st = sspi->InitializeSecurityContextW(&cred, &ctx, whost, req, 0, 0, &id, 0, NULL, &od, &attrs, &exp);
        rounds++;
        if (st == SEC_E_INCOMPLETE_MESSAGE) { incomplete++; continue; }
        if (ob[0].cbBuffer && ob[0].pvBuffer) {
            if (send_all(s, ob[0].pvBuffer, (int)ob[0].cbBuffer)) return fail("send", 0);
            sspi->FreeContextBuffer(ob[0].pvBuffer);
        }
        if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED) return fail("InitializeSecurityContext", (unsigned long)st);
        if (ib[1].BufferType == SECBUFFER_EXTRA) { memmove(io, io + have - ib[1].cbBuffer, ib[1].cbBuffer); have = (int)ib[1].cbBuffer; }
        else have = 0;
        if (st == SEC_E_OK) break;
    }
    /* what was negotiated */
    SecPkgContext_StreamSizes sizes;
    if ((st = sspi->QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes)) != SEC_E_OK) return fail("STREAM_SIZES", (unsigned long)st);
    SecPkgContext_ConnectionInfo ci;
    sspi->QueryContextAttributesW(&ctx, SECPKG_ATTR_CONNECTION_INFO, &ci);
    SecPkgContext_CipherInfo cinf;
    memset(&cinf, 0, sizeof cinf);
    sspi->QueryContextAttributesW(&ctx, SECPKG_ATTR_CIPHER_INFO, &cinf);
    struct { int status, ext; unsigned char size; unsigned char id[255]; } ap;
    memset(&ap, 0, sizeof ap);
    sspi->QueryContextAttributesW(&ctx, SECPKG_ATTR_APPLICATION_PROTOCOL, &ap);
    PCCERT_CONTEXT cert = NULL;
    if ((st = sspi->QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &cert)) != SEC_E_OK || !cert) return fail("REMOTE_CERT_CONTEXT", (unsigned long)st);
    char subject[128];
    CertGetNameStringA(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, subject, sizeof subject);
    DWORD policy = 0;
    if (manual) {
        CERT_CHAIN_PARA cp = { sizeof cp };
        PCCERT_CHAIN_CONTEXT chain;
        if (!CertGetCertificateChain(NULL, cert, NULL, cert->hCertStore, &cp, 0, NULL, &chain)) return fail("CertGetCertificateChain", GetLastError());
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl = { 0 };
        ssl.cbSize = sizeof ssl; ssl.dwAuthType = AUTHTYPE_SERVER; ssl.pwszServerName = whost;
        CERT_CHAIN_POLICY_PARA pp = { sizeof pp, 0, &ssl };
        CERT_CHAIN_POLICY_STATUS ps = { sizeof ps };
        CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain, &pp, &ps);
        policy = ps.dwError;
        printf("schan: manual validation: chain of %lu, trust status 0x%lx, SSL policy 0x%08lx\n",
               chain->rgpChain[0]->cElement, chain->TrustStatus.dwErrorStatus, ps.dwError);
        CertFreeCertificateChain(chain);
        if (policy) { CertFreeCertificateContext(cert); return fail("CertVerifyCertificateChainPolicy", policy); }
    }
    CertFreeCertificateContext(cert);
    /* the request: header | data | trailer in one buffer */
    char *msg = malloc(sizes.cbHeader + sizes.cbMaximumMessage + sizes.cbTrailer);
    int rl = snprintf(msg + sizes.cbHeader, sizes.cbMaximumMessage, "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: schan\r\n\r\n", path, host);
    SecBuffer eb[4] = { { sizes.cbHeader, SECBUFFER_STREAM_HEADER, msg }, { (unsigned long)rl, SECBUFFER_DATA, msg + sizes.cbHeader },
                        { sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, msg + sizes.cbHeader + rl }, { 0, SECBUFFER_EMPTY, NULL } };
    SecBufferDesc ed = { SECBUFFER_VERSION, 4, eb };
    if ((st = sspi->EncryptMessage(&ctx, 0, &ed, 0)) != SEC_E_OK) return fail("EncryptMessage", (unsigned long)st);
    if (send_all(s, msg, (int)(eb[0].cbBuffer + eb[1].cbBuffer + eb[2].cbBuffer))) return fail("send request", 0);
    /* the response */
    static char resp[4 << 20];
    unsigned long long rlen = 0;
    int records = 0, closed = 0;
    for (;;) {
        if (have == 0 || st == SEC_E_INCOMPLETE_MESSAGE) {
            int n = recv(s, io + have, (int)sizeof io - have, 0);
            if (n <= 0) break;                       /* the server closed */
            have += n;
        }
        SecBuffer db[4] = { { (unsigned long)have, SECBUFFER_DATA, io }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL }, { 0, SECBUFFER_EMPTY, NULL } };
        SecBufferDesc dd = { SECBUFFER_VERSION, 4, db };
        st = sspi->DecryptMessage(&ctx, &dd, 0, NULL);
        if (st == SEC_E_INCOMPLETE_MESSAGE) continue;
        if (st == SEC_I_CONTEXT_EXPIRED) { closed = 1; break; }
        if (st != SEC_E_OK) return fail("DecryptMessage", (unsigned long)st);
        SecBuffer *data = NULL, *extra = NULL;
        for (int i = 1; i < 4; i++) { if (db[i].BufferType == SECBUFFER_DATA) data = &db[i]; if (db[i].BufferType == SECBUFFER_EXTRA) extra = &db[i]; }
        if (data && data->cbBuffer && rlen + data->cbBuffer < sizeof resp) { memcpy(resp + rlen, data->pvBuffer, data->cbBuffer); rlen += data->cbBuffer; records++; }
        if (extra) { memmove(io, extra->pvBuffer, extra->cbBuffer); have = (int)extra->cbBuffer; }
        else have = 0;
    }
    /* shutdown: ApplyControlToken + one more InitializeSecurityContext gives the close_notify */
    DWORD shut = SCHANNEL_SHUTDOWN;
    SecBuffer sb[1] = { { sizeof shut, SECBUFFER_TOKEN, &shut } };
    SecBufferDesc sd = { SECBUFFER_VERSION, 1, sb };
    int notify_bytes = 0;
    if (sspi->ApplyControlToken(&ctx, &sd) == SEC_E_OK) {
        ob[0].BufferType = SECBUFFER_TOKEN; ob[0].pvBuffer = NULL; ob[0].cbBuffer = 0;
        if (sspi->InitializeSecurityContextW(&cred, &ctx, whost, req, 0, 0, NULL, 0, NULL, &od, &attrs, &exp) == SEC_E_OK && ob[0].cbBuffer) {
            notify_bytes = (int)ob[0].cbBuffer;
            send_all(s, ob[0].pvBuffer, (int)ob[0].cbBuffer);
            sspi->FreeContextBuffer(ob[0].pvBuffer);
        }
    }
    closesocket(s);
    sspi->DeleteSecurityContext(&ctx);
    sspi->FreeCredentialsHandle(&cred);
    /* the HTTP status and the body's CRC (after the blank line) */
    resp[rlen < sizeof resp ? rlen : sizeof resp - 1] = 0;
    char *body = strstr(resp, "\r\n\r\n");
    unsigned long long blen = body ? rlen - (unsigned long long)(body + 4 - resp) : 0;
    unsigned long crc = body ? crc32_update(0, (unsigned char *)body + 4, (size_t)blen) : 0;
    int status = 0;
    sscanf(resp, "HTTP/%*s %d", &status);
    char suite[64];
    WideCharToMultiByte(CP_UTF8, 0, cinf.szCipherSuite, -1, suite, sizeof suite, NULL, NULL);
    printf("RESULT schan OK proto=%s suite=%s status=%d body=%llu crc=%08lx records=%d rounds=%d incomplete=%d header=%lu trailer=%lu"
           " cert=\"%s\" alpn=%.*s closed=%d close_notify=%d\n",
           ci.dwProtocol == SP_PROT_TLS1_3_CLIENT ? "TLS1.3" : ci.dwProtocol == SP_PROT_TLS1_2_CLIENT ? "TLS1.2" : "?", suite, status, blen, crc,
           records, rounds, incomplete, sizes.cbHeader, sizes.cbTrailer, subject, ap.size, ap.id, closed, notify_bytes);
    return status ? 0 : 3;
}
