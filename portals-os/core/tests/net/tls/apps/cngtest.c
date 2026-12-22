/*
 * cngtest.c - bcrypt.dll (CNG) as programs use it directly (mingw-w64, -lbcrypt):
 * SHA-256/384 (FIPS 180-4 "abc"), HMAC-SHA256 (RFC 4231 case 2), AES-128-GCM
 * (GCM spec test case 4, then a wrong tag), AES-CBC with PKCS#7 padding round
 * trip, ECDH P-256 agreement between two generated keys (both sides equal),
 * an exported/imported public key, ECDSA P-256 sign + verify (and a refused
 * modified hash), PBKDF2-HMAC-SHA1 (RFC 6070), BCryptGenRandom.
 * Prints "check NAME ok|FAILED" lines and "RESULT cngtest OK checks=N".
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>

static int fails, checks;
static void check(int ok, const char *what) { checks++; if (!ok) fails++; printf("check %s %s\n", what, ok ? "ok" : "FAILED"); }
static int hexeq(const unsigned char *b, const char *hex)
{
    for (size_t i = 0; i < strlen(hex) / 2; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); if (b[i] != v) return 0; }
    return 1;
}
static void unhex(const char *hex, unsigned char *out) { for (size_t i = 0; i < strlen(hex) / 2; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); out[i] = (unsigned char)v; } }

int main(void)
{
    BCRYPT_ALG_HANDLE sha256, sha384, hmac, aes, aes2, ecdh, ecdsa, rng;
    unsigned char out[128];
    DWORD n;
    check(!BCryptOpenAlgorithmProvider(&sha256, BCRYPT_SHA256_ALGORITHM, NULL, 0), "open SHA256");
    DWORD objlen = 0, dlen = 0;
    BCryptGetProperty(sha256, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objlen, 4, &n, 0);
    BCryptGetProperty(sha256, BCRYPT_HASH_LENGTH, (PUCHAR)&dlen, 4, &n, 0);
    check(objlen > 0 && dlen == 32, "GetProperty ObjectLength / HashDigestLength");
    static unsigned char obj[4096];
    BCRYPT_HASH_HANDLE h;
    check(!BCryptCreateHash(sha256, &h, obj, objlen, NULL, 0, 0) && !BCryptHashData(h, (PUCHAR)"ab", 2, 0) && !BCryptHashData(h, (PUCHAR)"c", 1, 0) &&
          !BCryptFinishHash(h, out, 32, 0) && hexeq(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 abc (in pieces)");
    BCryptDestroyHash(h);
    BCryptOpenAlgorithmProvider(&sha384, BCRYPT_SHA384_ALGORITHM, NULL, 0);
    check(!BCryptHash(sha384, NULL, 0, (PUCHAR)"abc", 3, out, 48) &&
          hexeq(out, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"), "SHA-384 abc (BCryptHash)");
    check(!BCryptOpenAlgorithmProvider(&hmac, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG), "open HMAC-SHA256");
    check(!BCryptCreateHash(hmac, &h, NULL, 0, (PUCHAR)"Jefe", 4, 0) && !BCryptHashData(h, (PUCHAR)"what do ya want for nothing?", 28, 0) &&
          !BCryptFinishHash(h, out, 32, 0) && hexeq(out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "HMAC-SHA256 RFC 4231");
    BCryptDestroyHash(h);
    /* AES-GCM */
    check(!BCryptOpenAlgorithmProvider(&aes, BCRYPT_AES_ALGORITHM, NULL, 0) &&
          !BCryptSetProperty(aes, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0), "open AES, GCM mode");
    unsigned char key[16], iv[12], pt[60], aad[20], ct[60], tag[16], back[60];
    unhex("feffe9928665731c6d6a8f9467308308", key);
    unhex("cafebabefacedbaddecaf888", iv);
    unhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", pt);
    unhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", aad);
    BCRYPT_KEY_HANDLE k;
    check(!BCryptGenerateSymmetricKey(aes, &k, NULL, 0, key, 16, 0), "AES key");
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = iv; ai.cbNonce = 12; ai.pbAuthData = aad; ai.cbAuthData = 20; ai.pbTag = tag; ai.cbTag = 16;
    check(!BCryptEncrypt(k, pt, 60, &ai, NULL, 0, ct, 60, &n, 0) && n == 60 && hexeq(tag, "5bc94fbc3221a5db94fae95ae7121a47") &&
          hexeq(ct, "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091"),
          "AES-128-GCM encrypt (GCM test case 4)");
    check(!BCryptDecrypt(k, ct, 60, &ai, NULL, 0, back, 60, &n, 0) && !memcmp(back, pt, 60), "AES-128-GCM decrypt");
    tag[0] ^= 1;
    check(BCryptDecrypt(k, ct, 60, &ai, NULL, 0, back, 60, &n, 0) == (NTSTATUS)0xC000A002, "AES-GCM wrong tag: STATUS_AUTH_TAG_MISMATCH");
    BCryptDestroyKey(k);
    /* AES-CBC with padding */
    BCryptOpenAlgorithmProvider(&aes2, BCRYPT_AES_ALGORITHM, NULL, 0);
    BCryptSetProperty(aes2, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof(BCRYPT_CHAIN_MODE_CBC), 0);
    unsigned char k256[32], civ[16], civ2[16], cbc[64], plain[64];
    for (int i = 0; i < 32; i++) k256[i] = (unsigned char)i;
    memset(civ, 7, 16); memcpy(civ2, civ, 16);
    BCryptGenerateSymmetricKey(aes2, &k, NULL, 0, k256, 32, 0);
    const char *msg = "Portals CNG AES-256-CBC padding test!";
    DWORD clen = 0, plen = 0;
    check(!BCryptEncrypt(k, (PUCHAR)msg, (ULONG)strlen(msg), NULL, civ, 16, cbc, sizeof cbc, &clen, BCRYPT_BLOCK_PADDING) && clen == 48 &&
          !BCryptDecrypt(k, cbc, clen, NULL, civ2, 16, plain, sizeof plain, &plen, BCRYPT_BLOCK_PADDING) && plen == strlen(msg) && !memcmp(plain, msg, plen),
          "AES-256-CBC + PKCS#7 padding round trip");
    BCryptDestroyKey(k);
    /* ECDH P-256 */
    check(!BCryptOpenAlgorithmProvider(&ecdh, BCRYPT_ECDH_P256_ALGORITHM, NULL, 0), "open ECDH_P256");
    BCRYPT_KEY_HANDLE a, b, bpub;
    check(!BCryptGenerateKeyPair(ecdh, &a, 256, 0) && !BCryptFinalizeKeyPair(a, 0) && !BCryptGenerateKeyPair(ecdh, &b, 256, 0) && !BCryptFinalizeKeyPair(b, 0), "two P-256 key pairs");
    unsigned char blob[200];
    DWORD bl = 0;
    check(!BCryptExportKey(b, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &bl, 0) && bl == 8 + 64 && ((BCRYPT_ECCKEY_BLOB *)blob)->dwMagic == BCRYPT_ECDH_PUBLIC_P256_MAGIC,
          "export ECCPUBLICBLOB");
    check(!BCryptImportKeyPair(ecdh, NULL, BCRYPT_ECCPUBLIC_BLOB, &bpub, blob, bl, 0), "import ECCPUBLICBLOB");
    BCryptExportKey(a, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &bl, 0);
    BCRYPT_KEY_HANDLE apub;
    BCryptImportKeyPair(ecdh, NULL, BCRYPT_ECCPUBLIC_BLOB, &apub, blob, bl, 0);
    BCRYPT_SECRET_HANDLE s1, s2;
    unsigned char z1[32], z2[32];
    DWORD zl1 = 0, zl2 = 0;
    check(!BCryptSecretAgreement(a, bpub, &s1, 0) && !BCryptSecretAgreement(b, apub, &s2, 0) &&
          !BCryptDeriveKey(s1, BCRYPT_KDF_RAW_SECRET, NULL, z1, 32, &zl1, 0) && !BCryptDeriveKey(s2, BCRYPT_KDF_RAW_SECRET, NULL, z2, 32, &zl2, 0) &&
          zl1 == 32 && !memcmp(z1, z2, 32), "ECDH: both sides get the same secret");
    BCryptBuffer kp = { sizeof(BCRYPT_SHA256_ALGORITHM), KDF_HASH_ALGORITHM, (PVOID)BCRYPT_SHA256_ALGORITHM };
    BCryptBufferDesc kd = { BCRYPTBUFFER_VERSION, 1, &kp };
    check(!BCryptDeriveKey(s1, BCRYPT_KDF_HASH, &kd, z1, 32, &zl1, 0) && !BCryptDeriveKey(s2, BCRYPT_KDF_HASH, &kd, z2, 32, &zl2, 0) && !memcmp(z1, z2, 32),
          "ECDH + KDF_HASH(SHA256)");
    BCryptDestroySecret(s1); BCryptDestroySecret(s2);
    /* ECDSA P-256 */
    check(!BCryptOpenAlgorithmProvider(&ecdsa, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0), "open ECDSA_P256");
    BCRYPT_KEY_HANDLE sk;
    BCryptGenerateKeyPair(ecdsa, &sk, 256, 0);
    BCryptFinalizeKeyPair(sk, 0);
    unsigned char digest[32], sig[64];
    DWORD sl = 0;
    BCryptHash(sha256, NULL, 0, (PUCHAR)"sign me", 7, digest, 32);
    check(!BCryptSignHash(sk, NULL, digest, 32, sig, sizeof sig, &sl, 0) && sl == 64 && !BCryptVerifySignature(sk, NULL, digest, 32, sig, 64, 0),
          "ECDSA P-256 sign + verify");
    digest[5] ^= 1;
    check(BCryptVerifySignature(sk, NULL, digest, 32, sig, 64, 0) == (NTSTATUS)0xC000A000, "ECDSA: changed hash refused (STATUS_INVALID_SIGNATURE)");
    /* PBKDF2 (RFC 6070) */
    BCRYPT_ALG_HANDLE hsha1;
    BCryptOpenAlgorithmProvider(&hsha1, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    check(!BCryptDeriveKeyPBKDF2(hsha1, (PUCHAR)"password", 8, (PUCHAR)"salt", 4, 4096, out, 20, 0) && hexeq(out, "4b007901b765489abead49d926f721d065a429c1"),
          "PBKDF2-HMAC-SHA1 4096 rounds (RFC 6070)");
    /* random */
    unsigned char r1[32] = { 0 }, r2[32] = { 0 };
    BCryptOpenAlgorithmProvider(&rng, BCRYPT_RNG_ALGORITHM, NULL, 0);
    check(!BCryptGenRandom(rng, r1, 32, 0) && !BCryptGenRandom(NULL, r2, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) && memcmp(r1, r2, 32), "BCryptGenRandom");
    printf("RESULT cngtest %s checks=%d failed=%d\n", fails ? "FAIL" : "OK", checks, fails);
    return fails != 0;
}
