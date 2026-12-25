/* certmt.c FILE...: eight threads check the certificate chain FILE[0] (leaf) with the other files as what the server sent,
 * against the machine's root store, over and over, each with its own context: every answer must be the same.
 * RESULT certmt OK n=N bad=0 */
#include <windows.h>
#include <wincrypt.h>
#include <stdio.h>
#include <stdlib.h>
static BYTE *der[4]; static DWORD len[4]; static int files; static LONG bad, n, codes;
static DWORD WINAPI run(void *p)
{
    int rounds = (int)(INT_PTR)p;
    for (int i = 0; i < rounds; i++) {
        PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, der[0], len[0]);
        HCERTSTORE s = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
        for (int k = 1; k < files; k++) CertAddEncodedCertificateToStore(s, X509_ASN_ENCODING, der[k], len[k], CERT_STORE_ADD_ALWAYS, NULL);
        CertAddEncodedCertificateToStore(s, X509_ASN_ENCODING, der[0], len[0], CERT_STORE_ADD_ALWAYS, NULL);
        CERT_CHAIN_PARA para; memset(&para, 0, sizeof para); para.cbSize = sizeof para;
        PCCERT_CHAIN_CONTEXT ch = NULL;
        DWORD st = 0xFFFFFFFF;
        if (CertGetCertificateChain(NULL, c, NULL, s, &para, 0, NULL, &ch)) { st = ch->TrustStatus.dwErrorStatus; CertFreeCertificateChain(ch); }
        if (st) { InterlockedIncrement(&bad); InterlockedOr(&codes, (LONG)st); }
        InterlockedIncrement(&n);
        CertCloseStore(s, 0);
        CertFreeCertificateContext(c);
    }
    return 0;
}
int main(int argc, char **argv)
{
    HANDLE t[8];
    int rounds = argc > 2 ? atoi(argv[1]) : 0;
    for (int i = 2; i < argc && files < 4; i++, files++) {
        static char pem[4][8192];
        FILE *f = fopen(argv[i], "rb");
        if (!f) { printf("RESULT certmt FAIL no %s\n", argv[i]); return 1; }
        size_t k = fread(pem[files], 1, sizeof pem[0] - 1, f); fclose(f);
        der[files] = malloc(8192); len[files] = 8192;
        if (!CryptStringToBinaryA(pem[files], (DWORD)k, CRYPT_STRING_BASE64HEADER, der[files], &len[files], NULL, NULL)) { printf("RESULT certmt FAIL pem\n"); return 1; }
    }
    for (int i = 0; i < 8; i++) t[i] = CreateThread(NULL, 0, run, (void *)(INT_PTR)rounds, 0, NULL);
    WaitForMultipleObjects(8, t, TRUE, INFINITE);
    printf("RESULT certmt %s n=%ld bad=%ld codes=%lx\n", bad ? "FAIL" : "OK", n, bad, codes);
    return bad != 0;
}
