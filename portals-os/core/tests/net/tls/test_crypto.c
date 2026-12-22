/*
 * test_crypto.c - the primitives of core/net/tls against published test
 * vectors (FIPS 180-4 / NIST CAVP examples, RFC 4231 HMAC, RFC 5869 HKDF,
 * FIPS 197 AES, the GCM specification's test cases, RFC 8439 ChaCha20-
 * Poly1305, RFC 7748 X25519, RFC 6979 ECDSA), then against the vectors
 * gen_vectors.py made with OpenSSL (random sizes, RSA 2048..4096, P-384...).
 * Each test runs twice: with AES-NI/PCLMULQDQ (if the CPU has them) and
 * with the portable constant-time code.
 *   test_crypto VECTORS_FILE
 */
#include "../../../net/tls/crypto.h"
#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int unhex(const char *s, u8 *out)
{
    if (!strcmp(s, "-")) return 0;
    int n = 0;
    for (; s[0] && s[1]; s += 2) { unsigned v; sscanf(s, "%2x", &v); out[n++] = (u8)v; }
    return n;
}
static int eqhex(const u8 *b, size_t n, const char *hex)
{
    u8 t[1024];
    int m = unhex(hex, t);
    return (size_t)m == n && !memcmp(b, t, n);
}
static int hid(const char *name)
{
    if (!strcmp(name, "sha1")) return HASH_SHA1;
    if (!strcmp(name, "sha256")) return HASH_SHA256;
    if (!strcmp(name, "sha384")) return HASH_SHA384;
    if (!strcmp(name, "sha512")) return HASH_SHA512;
    return 0;
}

static void official(void)
{
    u8 o[128], k[64], b[256];
    /* SHA */
    hash_once(hash_get(HASH_SHA1), "abc", 3, o);
    CHECK(eqhex(o, 20, "a9993e364706816aba3e25717850c26c9cd0d89d"), "sha1 abc");
    hash_once(hash_get(HASH_SHA256), "abc", 3, o);
    CHECK(eqhex(o, 32, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc");
    hash_once(hash_get(HASH_SHA256), "", 0, o);
    CHECK(eqhex(o, 32, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256 empty");
    const char *m56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    hash_once(hash_get(HASH_SHA256), m56, 56, o);
    CHECK(eqhex(o, 32, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256 56");
    hash_once(hash_get(HASH_SHA384), "abc", 3, o);
    CHECK(eqhex(o, 48, "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"), "sha384 abc");
    hash_once(hash_get(HASH_SHA512), "abc", 3, o);
    CHECK(eqhex(o, 64, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"), "sha512 abc");
    const char *m112 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    hash_once(hash_get(HASH_SHA512), m112, 112, o);
    CHECK(eqhex(o, 64, "8e959b75dae313da8cf4f72814fc143f8f7779c6eb9f7fa17299aeadb6889018501d289e4900f7e4331b99dec4b5433ac7d329eeb6dd26545e96e55b874be909"), "sha512 112");
    hash_ctx hc;                                  /* a million 'a' in odd pieces */
    hash_init(&hc, hash_get(HASH_SHA256));
    memset(b, 'a', sizeof b);
    for (int left = 1000000, step = 1; left > 0; step = step % 250 + 7) { int n = step < left ? step : left; hash_update(&hc, b, (size_t)n); left -= n; }
    hash_final(&hc, o);
    CHECK(eqhex(o, 32, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256 million a");
    /* HMAC (RFC 4231 test case 2) */
    const char *what = "what do ya want for nothing?";
    hmac(hash_get(HASH_SHA256), "Jefe", 4, what, 28, o);
    CHECK(eqhex(o, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "hmac-sha256");
    hmac(hash_get(HASH_SHA384), "Jefe", 4, what, 28, o);
    CHECK(eqhex(o, 48, "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e8e2240ca5e69e2c78b3239ecfab21649"), "hmac-sha384");
    hmac(hash_get(HASH_SHA512), "Jefe", 4, what, 28, o);
    CHECK(eqhex(o, 64, "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737"), "hmac-sha512");
    /* HKDF (RFC 5869 test case 1) */
    u8 ikm[22], salt[13], info[10], prk[32];
    memset(ikm, 0x0b, 22);
    for (int i = 0; i < 13; i++) salt[i] = (u8)i;
    for (int i = 0; i < 10; i++) info[i] = (u8)(0xf0 + i);
    hkdf_extract(hash_get(HASH_SHA256), salt, 13, ikm, 22, prk);
    CHECK(eqhex(prk, 32, "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"), "hkdf prk");
    hkdf_expand(hash_get(HASH_SHA256), prk, info, 10, o, 42);
    CHECK(eqhex(o, 42, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"), "hkdf okm");
    /* AES (FIPS 197 appendix C) */
    aes_key ak;
    u8 pt[16];
    for (int i = 0; i < 32; i++) k[i] = (u8)i;
    for (int i = 0; i < 16; i++) pt[i] = (u8)(i * 0x11);
    const char *aes_ct[3] = { "69c4e0d86a7b0430d8cdb78070b4c55a", "dda97ca4864cdfe06eaf70a0ec0d7191", "8ea2b7ca516745bfeafc49904b496089" };
    for (int i = 0; i < 3; i++) {
        aes_setkey(&ak, k, (size_t)(16 + 8 * i));
        aes_encrypt(&ak, pt, o);
        CHECK(eqhex(o, 16, aes_ct[i]), "aes-%d encrypt", 128 + 64 * i);
        aes_decrypt(&ak, o, o + 16);
        CHECK(!memcmp(o + 16, pt, 16), "aes-%d decrypt", 128 + 64 * i);
    }
    /* GCM (test cases 1-4 of the GCM specification) */
    gcm_key gk;
    u8 z[64] = { 0 }, iv[12] = { 0 }, tag[16];
    gcm_setkey(&gk, z, 16);
    gcm_seal(&gk, iv, 12, NULL, 0, NULL, 0, NULL, tag, 16);
    CHECK(eqhex(tag, 16, "58e2fccefa7e3061367f1d57a4e7455a"), "gcm tc1");
    gcm_seal(&gk, iv, 12, NULL, 0, z, 16, o, tag, 16);
    CHECK(eqhex(o, 16, "0388dace60b6a392f328c2b971b2fe78") && eqhex(tag, 16, "ab6e47d42cec13bdf53a67b21257bddf"), "gcm tc2");
    u8 key3[16], iv3[12], p3[64], a4[20];
    unhex("feffe9928665731c6d6a8f9467308308", key3);
    unhex("cafebabefacedbaddecaf888", iv3);
    unhex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255", p3);
    unhex("feedfacedeadbeeffeedfacedeadbeefabaddad2", a4);
    gcm_setkey(&gk, key3, 16);
    gcm_seal(&gk, iv3, 12, NULL, 0, p3, 64, o, tag, 16);
    CHECK(eqhex(o, 64, "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091473f5985")
          && eqhex(tag, 16, "4d5c2af327cd64a62cf35abd2ba6fab4"), "gcm tc3");
    gcm_seal(&gk, iv3, 12, a4, 20, p3, 60, o, tag, 16);
    CHECK(eqhex(tag, 16, "5bc94fbc3221a5db94fae95ae7121a47"), "gcm tc4");
    CHECK(gcm_open(&gk, iv3, 12, a4, 20, o, 60, b, tag, 16) == 0 && !memcmp(b, p3, 60), "gcm tc4 open");
    tag[3] ^= 1;
    CHECK(gcm_open(&gk, iv3, 12, a4, 20, o, 60, b, tag, 16) == -1, "gcm bad tag refused");
    /* ChaCha20-Poly1305 (RFC 8439 2.5.2 and 2.8.2) */
    u8 pk[32];
    unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", pk);
    poly1305_ctx pc;
    poly1305_init(&pc, pk);
    poly1305_update(&pc, (const u8 *)"Cryptographic Forum Research Group", 34);
    poly1305_final(&pc, tag);
    CHECK(eqhex(tag, 16, "a8061dc1305136c6c22b8baf0c0127a9"), "poly1305");
    const char *sun = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    u8 ck[32], cn[12], aad[12];
    for (int i = 0; i < 32; i++) ck[i] = (u8)(0x80 + i);
    unhex("070000004041424344454647", cn);
    unhex("50515253c0c1c2c3c4c5c6c7", aad);
    chacha20poly1305_seal(ck, cn, aad, 12, (const u8 *)sun, 114, b, tag);
    CHECK(eqhex(b, 16, "d31a8d34648e60db7b86afbc53ef7ec2") && eqhex(tag, 16, "1ae10b594f09e26a7e902ecbd0600691"), "chacha20-poly1305 aead");
    CHECK(chacha20poly1305_open(ck, cn, aad, 12, b, 114, o, tag) == 0 && !memcmp(o, sun, 114), "chacha20-poly1305 open");
    /* X25519 (RFC 7748 5.2 and 6.1) */
    u8 sc[32], u[32];
    unhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4", sc);
    unhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c", u);
    x25519(o, sc, u);
    CHECK(eqhex(o, 32, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"), "x25519 vector 1");
    unhex("4b66e9d4d1b4673c5ad22691957d6af5c11b6421e0ea01d42ca4169e7918ba0d", sc);
    unhex("e5210f12786811d3f4b7959d0538ae2c31dbe7106fc03c3efc4cd549c715a493", u);
    x25519(o, sc, u);
    CHECK(eqhex(o, 32, "95cbde9476e8907d7aade45cb4b873f88b595a68799fa152e6f8f7647aac7957"), "x25519 vector 2");
    u8 al[32], bo[32], ap[32], bp[32], s1[32], s2[32];
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", al);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", bo);
    x25519_base(ap, al); x25519_base(bp, bo);
    CHECK(eqhex(ap, 32, "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"), "x25519 alice public");
    CHECK(eqhex(bp, 32, "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"), "x25519 bob public");
    x25519(s1, al, bp); x25519(s2, bo, ap);
    CHECK(eqhex(s1, 32, "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742") && !memcmp(s1, s2, 32), "x25519 shared");
    /* x25519 1000 iterations (RFC 7748 5.2) */
    u8 kk[32] = { 9 }, uu[32] = { 9 }, t[32];
    for (int i = 0; i < 1000; i++) { x25519(t, kk, uu); memcpy(uu, kk, 32); memcpy(kk, t, 32); }
    CHECK(eqhex(kk, 32, "684cf59ba83309552800ef566f2f4d3c1c3887c49360e3875f2eb94d99532c51"), "x25519 1000 iterations");
    /* ECDSA P-256 / SHA-256 "sample" (RFC 6979 A.2.5) */
    u8 d[32], pub[65], hsh[64], r[48], s[48];
    unhex("C9AFA9D845BA75166B5C215767B1D6934E50C3DB36E89B127B8A622B120F6721", d);
    CHECK(ec_pubkey(EC_P256, d, pub) == 0 && eqhex(pub + 1, 64,
          "60FED4BA255A9D31C961EB74C6356D68C049B8923B61FA6CE669622E60F29FB67903FE1008B8BC99A41AE9E95628BC64F2F1B20C2D7E9F5177A3C294D4462299"),
          "p256 public key");
    hash_once(hash_get(HASH_SHA256), "sample", 6, hsh);
    CHECK(ecdsa_sign(EC_P256, d, hsh, 32, HASH_SHA256, r, s) == 0 &&
          eqhex(r, 32, "EFD48B2AACB6A8FD1140DD9CD45E81D69D2C877B56AAF991C34D0EA84EAF3716") &&
          eqhex(s, 32, "F7CB1C942D657C41D436C7A1B6E29F65F3E900DBB9AFF4064DC4AB2F843ACDA8"), "ecdsa p256 rfc6979");
    CHECK(ecdsa_verify(EC_P256, pub, 65, hsh, 32, r, s) == 0, "ecdsa p256 verify");
    hsh[0] ^= 1;
    CHECK(ecdsa_verify(EC_P256, pub, 65, hsh, 32, r, s) != 0, "ecdsa p256 wrong hash refused");
    /* TLS 1.3 key schedule: RFC 8448 section 3 (simple 1-RTT handshake). The ECDHE
     * keys and the CH..SH transcript hash are the trace's; everything else is derived. */
    {
        const hash_desc *H = hash_get(HASH_SHA256);
        u8 cpriv[32], spub[32], shared[32], cpub[32], zero[32] = { 0 }, early[32], empty[32], der[32], hs[32], ms[32], th[32], sec[32], key[16], iv[12];
        unhex("49af42ba7f7994852d713ef2784bcbcaa7911de26adc5642cb634540e7ea5005", cpriv);
        unhex("c9828876112095fe66762bdbf7c672e156d6cc253b833df1dd69b1b04e751f0f", spub);
        x25519_base(cpub, cpriv);
        CHECK(eqhex(cpub, 32, "99381de560e4bd43d23d8e435a7dbafeb3c06e51c13cae4d5413691e529aaf2c"), "rfc8448 client key share");
        CHECK(x25519_shared(shared, cpriv, spub) == 0 && eqhex(shared, 32, "8bd4054fb55b9d63fdfbacf9f04b9f0d35e6d63f537563efd46272900f89492d"), "rfc8448 ECDHE secret");
        hkdf_extract(H, NULL, 0, zero, 32, early);
        CHECK(eqhex(early, 32, "33ad0a1c607ec03b09e6cd9893680ce210adf300aa1f2660e1b22e10f170f92a"), "rfc8448 early secret");
        hash_once(H, "", 0, empty);
        hkdf_expand_label(H, early, "derived", empty, 32, der, 32);
        CHECK(eqhex(der, 32, "6f2615a108c702c5678f54fc9dbab69716c076189c48250cebeac3576c3611ba"), "rfc8448 derived secret");
        hkdf_extract(H, der, 32, shared, 32, hs);
        CHECK(eqhex(hs, 32, "1dc826e93606aa6fdc0aadc12f741b01046aa6b99f691ed221a9f0ca043fbeac"), "rfc8448 handshake secret");
        unhex("860c06edc07858ee8e78f0e7428c58edd6b43f2ca3e6e95f02ed063cf0e1cad8", th);
        hkdf_expand_label(H, hs, "c hs traffic", th, 32, sec, 32);
        CHECK(eqhex(sec, 32, "b3eddb126e067f35a780b3abf45e2d8f3b1a950738f52e9600746a0e27a55a21"), "rfc8448 client handshake traffic secret");
        hkdf_expand_label(H, hs, "s hs traffic", th, 32, sec, 32);
        CHECK(eqhex(sec, 32, "b67b7d690cc16c4e75e54213cb2d37b4e9c912bcded9105d42befd59d391ad38"), "rfc8448 server handshake traffic secret");
        hkdf_expand_label(H, sec, "key", NULL, 0, key, 16);
        hkdf_expand_label(H, sec, "iv", NULL, 0, iv, 12);
        CHECK(eqhex(key, 16, "3fce516009c21727d0f2e4e86ee403bc") && eqhex(iv, 12, "5d313eb2671276ee13000b30"), "rfc8448 server handshake key / iv");
        hkdf_expand_label(H, hs, "derived", empty, 32, der, 32);
        hkdf_extract(H, der, 32, zero, 32, ms);
        CHECK(eqhex(ms, 32, "18df06843d13a08bf2a449844c5f8a478001bc4d4c627984d5a41da8d0402919"), "rfc8448 master secret");
    }
    /* PBKDF2-HMAC-SHA1 (RFC 6070) */
    pbkdf2(hash_get(HASH_SHA1), "password", 8, "salt", 4, 4096, o, 20);
    CHECK(eqhex(o, 20, "4b007901b765489abead49d926f721d065a429c1"), "pbkdf2 rfc6070");
}

static void from_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { CHECK(0, "no vectors file %s", path); return; }
    static char line[70000];
    static rsa_key key;
    static u8 A[9000], B[9000], C[9000], D[9000], E[9000], O[9000];
    int counts[16] = { 0 };
    while (fgets(line, sizeof line, f)) {
        char *tok[12];
        int nt = 0;
        for (char *p = strtok(line, " \n"); p && nt < 12; p = strtok(NULL, " \n")) tok[nt++] = p;
        if (!nt) continue;
        if (!strcmp(tok[0], "gcm")) {
            int kl = unhex(tok[1], A), ivl = unhex(tok[2], B), al = unhex(tok[3], C), pl = unhex(tok[4], D), cl = unhex(tok[5], E);
            gcm_key g; u8 tag[16];
            gcm_setkey(&g, A, (size_t)kl);
            gcm_seal(&g, B, (size_t)ivl, C, (size_t)al, D, (size_t)pl, O, tag, 16);
            CHECK(cl == pl + 16 && !memcmp(O, E, (size_t)pl) && !memcmp(tag, E + pl, 16), "gcm vector (key %d, pt %d)", kl, pl);
            CHECK(gcm_open(&g, B, (size_t)ivl, C, (size_t)al, E, (size_t)pl, O, E + pl, 16) == 0 && !memcmp(O, D, (size_t)pl), "gcm open vector");
            /* the streaming interface in odd pieces */
            gcm_stream st; size_t pos = 0, step = 1;
            gcm_start(&st, &g, B, (size_t)ivl);
            for (int i = 0; i < al; i++) gcm_aad(&st, C + i, 1);
            while (pos < (size_t)pl) { size_t n = step < pl - pos ? step : pl - pos; gcm_crypt(&st, D + pos, O + pos, n, 1); pos += n; step = step * 3 % 97 + 1; }
            gcm_tag(&st, tag);
            CHECK(!memcmp(O, E, (size_t)pl) && !memcmp(tag, E + pl, 16), "gcm streaming vector");
            counts[0]++;
        } else if (!strcmp(tok[0], "chacha")) {
            unhex(tok[1], A); unhex(tok[2], B);
            int al = unhex(tok[3], C), pl = unhex(tok[4], D);
            unhex(tok[5], E);
            u8 tag[16];
            chacha20poly1305_seal(A, B, C, (size_t)al, D, (size_t)pl, O, tag);
            CHECK(!memcmp(O, E, (size_t)pl) && !memcmp(tag, E + pl, 16), "chacha vector (pt %d)", pl);
            CHECK(chacha20poly1305_open(A, B, C, (size_t)al, E, (size_t)pl, O, E + pl) == 0 && !memcmp(O, D, (size_t)pl), "chacha open");
            counts[1]++;
        } else if (!strcmp(tok[0], "x25519")) {
            unhex(tok[1], A); unhex(tok[2], B); unhex(tok[3], C); unhex(tok[4], D);
            x25519_base(O, A);
            CHECK(!memcmp(O, B, 32), "x25519 public vector");
            CHECK(x25519_shared(O, A, C) == 0 && !memcmp(O, D, 32), "x25519 shared vector");
            counts[2]++;
        } else if (!strcmp(tok[0], "ecdh")) {
            int c = !strcmp(tok[1], "p256") ? EC_P256 : EC_P384, sz = ec_size(c);
            unhex(tok[2], A); int pl = unhex(tok[3], B); unhex(tok[4], C); unhex(tok[5], D);
            CHECK(ec_pubkey(c, A, O) == 0 && !memcmp(O, B, (size_t)pl), "ec public key %s", tok[1]);
            CHECK(ec_ecdh(c, A, C, (size_t)pl, O) == 0 && !memcmp(O, D, (size_t)sz), "ecdh %s", tok[1]);
            C[pl - 1] ^= 1;
            CHECK(ec_ecdh(c, A, C, (size_t)pl, O) != 0, "ecdh %s point off the curve refused", tok[1]);
            counts[3]++;
        } else if (!strcmp(tok[0], "ecdsa")) {
            int c = !strcmp(tok[1], "p256") ? EC_P256 : EC_P384, sz = ec_size(c), h = hid(tok[2]);
            unhex(tok[3], A); int pl = unhex(tok[4], B), ml = unhex(tok[5], C);
            unhex(tok[6], D); unhex(tok[7], E);
            u8 hs[64], r[48], s[48];
            hash_once(hash_get(h), C, (size_t)ml, hs);
            CHECK(ecdsa_verify(c, B, (size_t)pl, hs, hash_get(h)->size, D, E) == 0, "ecdsa verify %s %s", tok[1], tok[2]);
            CHECK(ecdsa_sign(c, A, hs, hash_get(h)->size, h, r, s) == 0 && !memcmp(r, D, (size_t)sz) && !memcmp(s, E, (size_t)sz),
                  "ecdsa deterministic sign %s %s", tok[1], tok[2]);
            u8 der[120], r2[48], s2[48];
            int dl = ecdsa_sig_to_der(r, s, sz, der);
            CHECK(ecdsa_sig_from_der(der, (size_t)dl, sz, r2, s2) == 0 && !memcmp(r, r2, (size_t)sz) && !memcmp(s, s2, (size_t)sz), "ecdsa der round trip");
            counts[4]++;
        } else if (!strcmp(tok[0], "rsakey")) {
            memset(&key, 0, sizeof key);
            bn *parts[8] = { &key.n, &key.e, &key.d, &key.p, &key.q, &key.dp, &key.dq, &key.qinv };
            for (int i = 0; i < 8; i++) { int n = unhex(tok[1 + i], A); bn_from_bytes(parts[i], A, (size_t)n); }
            rsa_complete_key(&key);
            /* the same key with only n, e, d, p, q: rsa_complete_key must find dp, dq, qinv */
            rsa_key k2 = key;
            memset(&k2.dp, 0, sizeof k2.dp); memset(&k2.dq, 0, sizeof k2.dq); memset(&k2.qinv, 0, sizeof k2.qinv);
            rsa_complete_key(&k2);
            CHECK(!bn_cmp(&k2.dp, &key.dp) && !bn_cmp(&k2.dq, &key.dq) && !bn_cmp(&k2.qinv, &key.qinv), "rsa_complete_key");
            counts[5]++;
        } else if (!strcmp(tok[0], "pkcs1") || !strcmp(tok[0], "pss")) {
            int h = hid(tok[1]), ml = unhex(tok[2], A), sl = unhex(tok[3], B);
            u8 hs[64];
            hash_once(hash_get(h), A, (size_t)ml, hs);
            if (tok[0][1] == 'k') {
                CHECK(rsa_pkcs1_verify(&key, h, hs, B, (size_t)sl) == 0, "pkcs1 verify %d bits %s", key.bytes * 8, tok[1]);
                CHECK(rsa_pkcs1_sign(&key, h, hs, O) == 0 && !memcmp(O, B, (size_t)sl), "pkcs1 sign %d bits %s", key.bytes * 8, tok[1]);
                B[10] ^= 4;
                CHECK(rsa_pkcs1_verify(&key, h, hs, B, (size_t)sl) != 0, "pkcs1 bad signature refused");
            } else {
                CHECK(rsa_pss_verify(&key, h, hs, B, (size_t)sl, -1) == 0, "pss verify %d bits %s", key.bytes * 8, tok[1]);
                CHECK(rsa_pss_sign(&key, h, hs, O) == 0 && rsa_pss_verify(&key, h, hs, O, (size_t)sl, -1) == 0, "pss sign+verify %d bits", key.bytes * 8);
                hs[0] ^= 1;
                CHECK(rsa_pss_verify(&key, h, hs, B, (size_t)sl, -1) != 0, "pss wrong hash refused");
            }
            counts[6]++;
        } else if (!strcmp(tok[0], "hkdf")) {
            const hash_desc *h = hash_get(hid(tok[1]));
            int il = unhex(tok[2], A), sl = unhex(tok[3], B), nl = unhex(tok[4], C), ol = unhex(tok[5], D);
            u8 prk[64];
            hkdf_extract(h, sl ? B : NULL, (size_t)sl, A, (size_t)il, prk);
            hkdf_expand(h, prk, C, (size_t)nl, O, (size_t)ol);
            CHECK(!memcmp(O, D, (size_t)ol), "hkdf vector %s", tok[1]);
            counts[7]++;
        } else if (!strcmp(tok[0], "pbkdf2")) {
            const hash_desc *h = hash_get(hid(tok[1]));
            int pl = unhex(tok[2], A), sl = unhex(tok[3], B), it = atoi(tok[4]), ol = unhex(tok[5], C);
            pbkdf2(h, A, (size_t)pl, B, (size_t)sl, (u32)it, O, (size_t)ol);
            CHECK(!memcmp(O, C, (size_t)ol), "pbkdf2 vector");
            counts[8]++;
        }
    }
    fclose(f);
    printf("   vectors: gcm %d, chacha20-poly1305 %d, x25519 %d, ecdh %d, ecdsa %d, rsa keys %d (signatures %d), hkdf %d, pbkdf2 %d\n",
           counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7], counts[8]);
}

int main(int argc, char **argv)
{
    int ni = tls_have_aesni();
    for (int pass = 0; pass < 2; pass++) {
        tls_cpu_override = pass ? 0 : -1;
        printf("== crypto: %s\n", pass ? "portable constant-time code" : ni ? "AES-NI + PCLMULQDQ" : "portable code (no AES-NI on this CPU)");
        official();
        if (argc > 1) from_file(argv[1]);
    }
    printf("== crypto: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
