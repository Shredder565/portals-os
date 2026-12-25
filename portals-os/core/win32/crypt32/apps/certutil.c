/*
 * certutil.c - a small certutil for Portals (crypt32.dll, bcrypt.dll):
 *
 *   certutil -addstore root FILE        add the certificate(s) of FILE (PEM or DER)
 *                                       to the Root store (registry, HKLM)
 *   certutil -delstore root TEXT        delete Root certificates whose subject contains TEXT
 *   certutil -store root [TEXT]         list (subject, SHA-1), optionally filtered
 *   certutil -importpfx FILE [PASSWORD] the certificates and private keys of a .pfx file
 *                                       into the MY store of this user (CA certificates: CA)
 *   certutil -store my                  MY and CA are this user's, root the machine's
 *   certutil -verify FILE [HOST]        build the chain (CertGetCertificateChain) and apply
 *                                       the SSL policy (CertVerifyCertificateChainPolicy)
 *   certutil -hashfile FILE [SHA1|SHA256|SHA384|SHA512]
 * Built by build.sh (win32/<x>/apps): the functions are taken with GetProcAddress.
 */
#include <windows.h>
#include <wincrypt.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef HCERTSTORE (WINAPI *open_store_t)(LPCSTR, DWORD, HCRYPTPROV_LEGACY, DWORD, const void *);
typedef BOOL (WINAPI *add_t)(HCERTSTORE, DWORD, const BYTE *, DWORD, DWORD, PCCERT_CONTEXT *);
typedef BOOL (WINAPI *close_t)(HCERTSTORE, DWORD);
typedef PCCERT_CONTEXT (WINAPI *enum_t)(HCERTSTORE, PCCERT_CONTEXT);
typedef DWORD (WINAPI *name_t)(PCCERT_CONTEXT, DWORD, DWORD, void *, LPSTR, DWORD);
typedef BOOL (WINAPI *prop_t)(PCCERT_CONTEXT, DWORD, void *, DWORD *);
typedef BOOL (WINAPI *del_t)(PCCERT_CONTEXT);
typedef PCCERT_CONTEXT (WINAPI *dup_t)(PCCERT_CONTEXT);
typedef BOOL (WINAPI *free_t)(PCCERT_CONTEXT);
typedef PCCERT_CONTEXT (WINAPI *create_t)(DWORD, const BYTE *, DWORD);
typedef BOOL (WINAPI *s2b_t)(LPCSTR, DWORD, DWORD, BYTE *, DWORD *, DWORD *, DWORD *);
typedef BOOL (WINAPI *chain_t)(HCERTCHAINENGINE, PCCERT_CONTEXT, LPFILETIME, HCERTSTORE, PCERT_CHAIN_PARA, DWORD, LPVOID, PCCERT_CHAIN_CONTEXT *);
typedef BOOL (WINAPI *policy_t)(LPCSTR, PCCERT_CHAIN_CONTEXT, PCERT_CHAIN_POLICY_PARA, PCERT_CHAIN_POLICY_STATUS);
typedef void (WINAPI *freechain_t)(PCCERT_CHAIN_CONTEXT);
typedef HCERTSTORE (WINAPI *pfx_t)(CRYPT_DATA_BLOB *, LPCWSTR, DWORD);
typedef BOOL (WINAPI *addctx_t)(HCERTSTORE, PCCERT_CONTEXT, DWORD, PCCERT_CONTEXT *);
static HMODULE c32;
#define F(t, n) ((t)GetProcAddress(c32, n))

static unsigned char *slurp(const char *path, DWORD *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)n + 1);
    *len = (DWORD)fread(b, 1, (size_t)n, f);
    b[*len] = 0;
    fclose(f);
    return b;
}

/* every certificate in the file: PEM blocks, or one DER certificate */
static int each_cert(const char *path, int (*fn)(const BYTE *der, DWORD n, void *ctx), void *ctx)
{
    DWORD len;
    unsigned char *b = slurp(path, &len);
    if (!b) { printf("certutil: cannot read %s\n", path); return -1; }
    int count = 0;
    if (len && b[0] == 0x30) count += fn(b, len, ctx) == 0;
    else {
        char *p = (char *)b;
        while ((p = strstr(p, "-----BEGIN CERTIFICATE-----"))) {
            char *e = strstr(p, "-----END CERTIFICATE-----");
            if (!e) break;
            e += 25;
            DWORD n = 0;
            BYTE *der;
            if (F(s2b_t, "CryptStringToBinaryA")(p, (DWORD)(e - p), CRYPT_STRING_BASE64HEADER, NULL, &n, NULL, NULL) &&
                (der = malloc(n)) && F(s2b_t, "CryptStringToBinaryA")(p, (DWORD)(e - p), CRYPT_STRING_BASE64HEADER, der, &n, NULL, NULL)) {
                count += fn(der, n, ctx) == 0;
                free(der);
            }
            p = e;
        }
    }
    free(b);
    return count;
}

static int add_one(const BYTE *der, DWORD n, void *store)
{
    PCCERT_CONTEXT c = NULL;
    if (!F(add_t, "CertAddEncodedCertificateToStore")(store, X509_ASN_ENCODING, der, n, CERT_STORE_ADD_REPLACE_EXISTING, &c)) {
        printf("certutil: cannot add a certificate (error 0x%lx)\n", GetLastError());
        return -1;
    }
    char name[256];
    F(name_t, "CertGetNameStringA")(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, name, sizeof name);
    printf("Certificate \"%s\" added to store.\n", name);
    F(free_t, "CertFreeCertificateContext")(c);
    return 0;
}

static void sha1_text(PCCERT_CONTEXT c, char *out)
{
    BYTE h[20];
    DWORD n = 20;
    out[0] = 0;
    if (F(prop_t, "CertGetCertificateContextProperty")(c, CERT_SHA1_HASH_PROP_ID, h, &n))
        for (int i = 0; i < 20; i++) sprintf(out + 2 * i, "%02x", h[i]);
}

static int verify_one(const BYTE *der, DWORD n, void *host)
{
    PCCERT_CONTEXT c = F(create_t, "CertCreateCertificateContext")(X509_ASN_ENCODING, der, n);
    if (!c) { printf("certutil: not a certificate\n"); return -1; }
    CERT_CHAIN_PARA cp = { sizeof cp };
    PCCERT_CHAIN_CONTEXT chain = NULL;
    if (!F(chain_t, "CertGetCertificateChain")(NULL, c, NULL, NULL, &cp, 0, NULL, &chain)) { printf("certutil: no chain\n"); return -1; }
    printf("Chain: %lu element(s), trust error status 0x%lx\n", chain->rgpChain[0]->cElement, chain->TrustStatus.dwErrorStatus);
    for (DWORD i = 0; i < chain->rgpChain[0]->cElement; i++) {
        char name[256];
        F(name_t, "CertGetNameStringA")(chain->rgpChain[0]->rgpElement[i]->pCertContext, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, name, sizeof name);
        printf("  %lu: %s (0x%lx)\n", i, name, chain->rgpChain[0]->rgpElement[i]->TrustStatus.dwErrorStatus);
    }
    wchar_t wh[256] = L"";
    if (host) MultiByteToWideChar(CP_UTF8, 0, host, -1, wh, 256);
    SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl = { 0 };
    ssl.cbSize = sizeof ssl; ssl.dwAuthType = AUTHTYPE_SERVER; ssl.pwszServerName = host ? wh : NULL;
    CERT_CHAIN_POLICY_PARA pp = { sizeof pp, 0, &ssl };
    CERT_CHAIN_POLICY_STATUS ps = { sizeof ps };
    F(policy_t, "CertVerifyCertificateChainPolicy")(CERT_CHAIN_POLICY_SSL, chain, &pp, &ps);
    printf("SSL policy%s%s: %s (0x%08lx)\n", host ? " for " : "", host ? (char *)host : "", ps.dwError ? "FAILED" : "ok", ps.dwError);
    F(freechain_t, "CertFreeCertificateChain")(chain);
    F(free_t, "CertFreeCertificateContext")(c);
    return ps.dwError ? -1 : 0;
}

static void narrow(const wchar_t *w, char *s, int max) { WideCharToMultiByte(CP_UTF8, 0, w, -1, s, max, NULL, NULL); }

static int import_pfx(const char *file, const wchar_t *pw)
{
    DWORD len;
    CRYPT_DATA_BLOB b;
    b.pbData = slurp(file, &len); b.cbData = len;
    if (!b.pbData) { printf("certutil: cannot read %s\n", file); return 1; }
    HCERTSTORE f = F(pfx_t, "PFXImportCertStore")(&b, pw, CRYPT_EXPORTABLE);
    if (!f) { DWORD e = GetLastError(); printf("CertUtil: -importPFX command FAILED: 0x%lx%s\n", e, e == ERROR_INVALID_PASSWORD ? " (the password is not right)" : ""); return 1; }
    HCERTSTORE my = F(open_store_t, "CertOpenStore")(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"MY");
    HCERTSTORE ca = F(open_store_t, "CertOpenStore")(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_CURRENT_USER, L"CA");
    int keys = 0, rc = !my || !ca;
    PCCERT_CONTEXT c = NULL;
    while (!rc && (c = F(enum_t, "CertEnumCertificatesInStore")(f, c))) {
        char name[256];
        DWORD n = 0;
        BOOL key = F(prop_t, "CertGetCertificateContextProperty")(c, CERT_KEY_PROV_INFO_PROP_ID, NULL, &n);
        F(name_t, "CertGetNameStringA")(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, name, sizeof name);
        if (!F(addctx_t, "CertAddCertificateContextToStore")(key ? my : ca, c, CERT_STORE_ADD_REPLACE_EXISTING, NULL)) { printf("certutil: cannot add \"%s\" (0x%lx)\n", name, GetLastError()); rc = 1; }
        else printf("Certificate \"%s\" added to store %s%s.\n", name, key ? "MY" : "CA", key ? ", with its private key" : "");
        keys += key;
    }
    if (my) F(close_t, "CertCloseStore")(my, 0);
    if (ca) F(close_t, "CertCloseStore")(ca, 0);
    F(close_t, "CertCloseStore")(f, 0);
    printf(rc ? "CertUtil: -importPFX command FAILED (%d)\n" : "CertUtil: -importPFX command completed successfully (%d with a key).\n", keys);
    return rc;
}

int wmain(int argc, wchar_t **argv)
{
    c32 = LoadLibraryW(L"crypt32.dll");
    if (!c32) { printf("certutil: no crypt32.dll\n"); return 1; }
    char a[4][260] = { "" };
    for (int i = 1; i < argc && i <= 4; i++) narrow(argv[i], a[i - 1], 260);
    if (argc >= 4 && (!_stricmp(a[0], "-addstore") || !_stricmp(a[0], "-delstore") || !_stricmp(a[0], "-store")) || (argc >= 3 && !_stricmp(a[0], "-store"))) {
        wchar_t store_name[64];
        MultiByteToWideChar(CP_UTF8, 0, a[1], -1, store_name, 64);
        HCERTSTORE s = F(open_store_t, "CertOpenStore")(CERT_STORE_PROV_SYSTEM_W, 0, 0, !_stricmp(a[1], "my") || !_stricmp(a[1], "ca") ? CERT_SYSTEM_STORE_CURRENT_USER : CERT_SYSTEM_STORE_LOCAL_MACHINE, store_name);
        if (!s) { printf("certutil: cannot open store %s\n", a[1]); return 1; }
        int rc = 0;
        if (!_stricmp(a[0], "-addstore")) {
            int n = each_cert(a[2], add_one, s);
            printf(n > 0 ? "CertUtil: -addstore command completed successfully (%d).\n" : "CertUtil: -addstore command FAILED (%d)\n", n);
            rc = n <= 0;
        } else {
            int listed = 0, deleted = 0;
            PCCERT_CONTEXT c = NULL;
            while ((c = F(enum_t, "CertEnumCertificatesInStore")(s, c))) {
                char name[256], h[48];
                F(name_t, "CertGetNameStringA")(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, name, sizeof name);
                if (argc >= 4 && !strstr(name, a[2])) continue;
                if (!_stricmp(a[0], "-delstore")) {
                    F(del_t, "CertDeleteCertificateFromStore")(F(dup_t, "CertDuplicateCertificateContext")(c));
                    printf("Deleted \"%s\"\n", name);
                    deleted++;
                } else {
                    sha1_text(c, h);
                    printf("  %s  %s\n", h, name);
                    listed++;
                }
            }
            if (!_stricmp(a[0], "-store")) printf("CertUtil: %d certificate(s) in %s\n", listed, a[1]);
            else printf("CertUtil: %d certificate(s) deleted\n", deleted);
        }
        F(close_t, "CertCloseStore")(s, 0);
        return rc;
    }
    if (argc >= 3 && !_stricmp(a[0], "-importpfx")) return import_pfx(a[1], argc >= 4 ? argv[3] : L"");
    if (argc >= 3 && !_stricmp(a[0], "-verify")) return each_cert(a[1], verify_one, argc >= 4 ? a[2] : NULL) > 0 ? 0 : 1;
    if (argc >= 3 && !_stricmp(a[0], "-hashfile")) {
        typedef LONG (WINAPI *open_alg_t)(void **, const wchar_t *, const wchar_t *, ULONG);
        typedef LONG (WINAPI *hash_t)(void *, BYTE *, ULONG, BYTE *, ULONG, BYTE *, ULONG);
        HMODULE bc = LoadLibraryW(L"bcrypt.dll");
        open_alg_t open_alg = bc ? (open_alg_t)GetProcAddress(bc, "BCryptOpenAlgorithmProvider") : NULL;
        hash_t hash = bc ? (hash_t)GetProcAddress(bc, "BCryptHash") : NULL;
        wchar_t alg[16] = L"SHA1";
        if (argc >= 4) MultiByteToWideChar(CP_UTF8, 0, a[2], -1, alg, 16);
        void *h;
        DWORD len;
        unsigned char *b = slurp(a[1], &len);
        BYTE d[64];
        ULONG dl = !_wcsicmp(alg, L"SHA256") ? 32 : !_wcsicmp(alg, L"SHA384") ? 48 : !_wcsicmp(alg, L"SHA512") ? 64 : 20;
        if (!b || !open_alg || open_alg(&h, alg, NULL, 0) || hash(h, NULL, 0, b, len, d, dl)) { printf("certutil: cannot hash\n"); return 1; }
        printf("%ls hash of %s:\n", alg, a[1]);
        for (ULONG i = 0; i < dl; i++) printf("%02x", d[i]);
        printf("\nCertUtil: -hashfile command completed successfully.\n");
        return 0;
    }
    printf("usage: certutil -addstore root FILE | -delstore root TEXT | -store root [TEXT] | -importpfx FILE [PASSWORD] | -verify FILE [HOST] | -hashfile FILE [ALG]\n");
    return 2;
}
