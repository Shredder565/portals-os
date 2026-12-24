/*
 * test_vectors.c - the Wi-Fi cryptography against published test vectors:
 *   PBKDF2 passphrase -> PMK     IEEE 802.11 Annex J.4.2
 *   PRF (HMAC-SHA1)              IEEE 802.11 Annex J.3.2
 *   (PTK derivation, EAPOL MICs, KDF-SHA256: crosscheck.py, against Python)
 *   AES-CCM                      RFC 3610 packet vectors 1, 2, 3, 13
 *   CCMP MPDU                    IEEE 802.11 Annex J.6.4 (CCMP-128 test vector)
 *   AES key wrap                 RFC 3394 4.1
 *   AES-CMAC                     RFC 4493 section 4
 * plus frame parsing/building and the data path conversions.
 * With "--oracle" it reads requests on stdin and prints results, so
 * crosscheck.py can compare thousands of random cases with Python's
 * `cryptography` package (an independent implementation).
 */
#include "../../../net/wifi/ieee80211.h"

static int fails, checks;
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int unhex(const char *s, u8 *out)
{
    int n = 0;
    for (; s[0] && s[1]; s += 2) { if (hexval(s[0]) < 0) { s--; continue; } out[n++] = (u8)(hexval(s[0]) << 4 | hexval(s[1])); }
    return n;
}
static void puthex(const u8 *p, int n) { for (int i = 0; i < n; i++) printf("%02x", p[i]); printf("\n"); }
static void check(const char *name, const u8 *got, const char *want_hex)
{
    u8 want[512];
    int n = unhex(want_hex, want);
    checks++;
    if (memcmp(got, want, (size_t)n)) { fails++; printf("FAIL %s\n  got  ", name); puthex(got, n); printf("  want %s\n", want_hex); }
    else printf("ok   %s\n", name);
}
static void expect(const char *name, int cond) { checks++; if (!cond) { fails++; printf("FAIL %s\n", name); } else printf("ok   %s\n", name); }

static void test_pmk(void)
{
    u8 pmk[32];
    wpa_psk_to_pmk("password", (const u8 *)"IEEE", 4, pmk);
    check("PBKDF2 'password'/'IEEE' (802.11 J.4.2 #1)", pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e");
    wpa_psk_to_pmk("ThisIsAPassword", (const u8 *)"ThisIsASSID", 11, pmk);
    check("PBKDF2 'ThisIsAPassword'/'ThisIsASSID' (#2)", pmk, "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af");
    wpa_psk_to_pmk("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", (const u8 *)"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ", 32, pmk);
    check("PBKDF2 32 x 'a' / 32 x 'Z' (#3)", pmk, "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62");
}

static void test_prf(void)
{
    u8 key[80], data[80], out[64];
    memset(key, 0x0b, 20);
    wpa_prf_sha1(key, 20, "prefix", (const u8 *)"Hi There", 8, out, 64);
    check("PRF-512 test 1 (802.11 J.3.2)", out, "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a");
    wpa_prf_sha1((const u8 *)"Jefe", 4, "prefix", (const u8 *)"what do ya want for nothing?", 28, out, 64);
    check("PRF-512 test 2", out, "51f4de5b33f249adf81aeb713a3c20f4fe631446fabdfa58244759ae58ef9009a99abf4eac2ca5fa87e692c440eb40023e7babb206d61de7b92f41529092b8fc");
    memset(key, 0xaa, 20); memset(data, 0xdd, 50);
    wpa_prf_sha1(key, 20, "prefix", data, 50, out, 64);
    check("PRF-512 test 3", out, "e1ac546ec4cb636f9976487be5c86be17a0252ca5d8d8df12cfb0473525249ce9dd8d177ead710bc9b590547239107aef7b4abd43d87f0a68f1cbd9e2b6f7607");
}

static void ccm_vec(const char *name, const char *key, const char *nonce, const char *aad, const char *pt, int M, const char *ct)
{
    u8 k[16], n[16], a[64], p[128], c[160], want[160], back[160];
    aes_key ak;
    unhex(key, k);
    int nl = unhex(nonce, n), al = unhex(aad, a), pl = unhex(pt, p), cl = unhex(ct, want);
    aes_setkey(&ak, k, 16);
    aes_ccm_seal(&ak, n, nl, a, al, p, pl, c, M);
    checks++;
    if (cl != pl + M || memcmp(c, want, (size_t)cl)) { fails++; printf("FAIL %s\n  got  ", name); puthex(c, pl + M); }
    else printf("ok   %s\n", name);
    int r = aes_ccm_open(&ak, n, nl, a, al, c, pl + M, back, M);
    expect("  ... decrypts", r == pl && !memcmp(back, p, (size_t)pl));
    c[pl / 2] ^= 1;
    expect("  ... a flipped bit is rejected", aes_ccm_open(&ak, n, nl, a, al, c, pl + M, back, M) < 0);
}

static void test_ccm(void)
{
    const char *K = "C0C1C2C3C4C5C6C7C8C9CACBCCCDCECF";
    ccm_vec("AES-CCM RFC 3610 packet vector #1", K, "00000003020100A0A1A2A3A4A5", "0001020304050607",
            "08090A0B0C0D0E0F101112131415161718191A1B1C1D1E", 8,
            "588C979A61C663D2F066D0C2C0F989806D5F6B61DAC38417E8D12CFDF926E0");
    ccm_vec("AES-CCM RFC 3610 packet vector #2", K, "00000004030201A0A1A2A3A4A5", "0001020304050607",
            "08090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F", 8,
            "72C91A36E135F8CF291CA894085C87E3CC15C439C9E43A3BA091D56E10400916");
    ccm_vec("AES-CCM RFC 3610 packet vector #3", K, "00000005040302A0A1A2A3A4A5", "0001020304050607",
            "08090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F20", 8,
            "51B1E5F44A197D1DA46B0F8E2D282AE871E838BB64DA8596574ADAA76FBD9FB0C5");
    ccm_vec("AES-CCM RFC 3610 packet vector #7 (M = 10)", K, "00000009080706A0A1A2A3A4A5", "0001020304050607",
            "08090A0B0C0D0E0F101112131415161718191A1B1C1D1E", 10,
            "0135D1B2C95F41D5D1D4FEC185D166B8094E999DFED96C048C56602C97ACBB7490");
}

static void test_ccmp(void)
{
    /* IEEE 802.11-2012 M.6.4 (2016/2020: J.6.4): CCMP-128 test vector */
    u8 tk[16], f[128], want[128];
    aes_key k;
    unhex("c97c1f67ce371185514a8a19f2bdd52f", tk);
    aes_setkey(&k, tk, 16);
    int n = unhex("08480c230fd2e128a57c5030f1844408abaea5b8fcba8033" "f8ba1a55d02f85ae967bb62fb6cda8eb7e78a050", f);
    f[0] = 0x08; f[1] = 0x48; f[2] = 0xc3; f[3] = 0x2c;
    int wn = unhex("0848c32c0fd2e128a57c5030f1844408abaea5b8fcba80330ce70020769703b5f3d0a2fe9a3dbf2342a643e43246e80c3c04d0197845ce0b16f97623", want);
    u8 orig[128];
    memcpy(orig, f, (size_t)n);
    int e = ccmp_encrypt(&k, f, n, 24, 0xb5039776e70cull, 0);
    checks++;
    if (e != wn || memcmp(f, want, (size_t)wn)) { fails++; printf("FAIL CCMP MPDU (802.11 J.6.4)\n  got  "); puthex(f, e); }
    else printf("ok   CCMP MPDU (802.11 J.6.4): header, ciphertext and MIC\n");
    u64 pn = 0;
    int dl = ccmp_decrypt(&k, f, e, 24, &pn);
    expect("  ... decrypts, PN recovered", dl == n && pn == 0xb5039776e70cull && !memcmp(f + 24, orig + 24, (size_t)n - 24));
}

static void test_wrap_cmac(void)
{
    u8 kek[16], in[16], out[40], back[40], key[16], msg[64], mac[16];
    aes_key k;
    unhex("000102030405060708090A0B0C0D0E0F", kek); unhex("00112233445566778899AABBCCDDEEFF", in);
    aes_setkey(&k, kek, 16);
    aes_wrap(&k, in, 16, out);
    check("AES key wrap RFC 3394 4.1", out, "1FA68B0A8112B447AEF34BD8FB5A7B829D3E862371D2CFE5");
    expect("  ... unwraps", aes_unwrap(&k, out, 24, back) == 0 && !memcmp(back, in, 16));
    out[3] ^= 0x80;
    expect("  ... a damaged wrap is rejected", aes_unwrap(&k, out, 24, back) < 0);
    unhex("2b7e151628aed2a6abf7158809cf4f3c", key);
    aes_setkey(&k, key, 16);
    unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710", msg);
    aes_cmac(&k, msg, 0, mac);  check("AES-CMAC RFC 4493 example 1 (empty)", mac, "bb1d6929e95937287fa37d129b756746");
    aes_cmac(&k, msg, 16, mac); check("AES-CMAC RFC 4493 example 2 (16 bytes)", mac, "070a16b46b4d4144f79bdd9dd04a287c");
    aes_cmac(&k, msg, 40, mac); check("AES-CMAC RFC 4493 example 3 (40 bytes)", mac, "dfa66747de9ae63030ca32611497c827");
    aes_cmac(&k, msg, 64, mac); check("AES-CMAC RFC 4493 example 4 (64 bytes)", mac, "51f0bebf7e3b9d92fc49741779363cfe");
}

/* ---- frames --------------------------------------------------------------------- */
static int eth_count; static u8 eth_last[2400]; static int eth_last_len;
static void eth_cb(void *ctx, const u8 *e, int len) { (void)ctx; eth_count++; memcpy(eth_last, e, (size_t)len); eth_last_len = len; }

static void test_frames(void)
{
    /* a beacon: WPA2/WPA3 transition network, HT + VHT + HE, hidden behind junk-free elements */
    u8 b[512];
    int n = unhex("80000000ffffffffffff0211223344550211223344551000" "8877665544332211" "6400" "1104"
                  "0007506f7274616c73" "010882848b960c121824" "03010b" "050400020000" "0706444520010d14"
                  "32043048606c"
                  "30180100000fac040100000fac040200000fac02000fac088000"   /* RSN: CCMP/CCMP, PSK + SAE, MFPC */
                  "2d1aef0903ffff000000000000000000000000000000000000000000"
                  "3d160b000000000000000000000000000000000000000000"
                  "bf0c3278910ffaff0000faff0000" "c005000000fcff"
                  "ff1b23010808000080440230000d009f00000cfafffaff391cc7711c07"
                  "f40120"
                  "dd180050f2020101800003a4000027a4000042435e0062322f00", b);
    wifi_bss bss;
    expect("beacon parses", wifi_parse_beacon(b, n, &bss, 11, 0, -55, 1000) == 0);
    expect("  SSID, channel, interval", bss.ssid_len == 7 && !memcmp(bss.ssid, "Portals", 7) && bss.channel == 11 && bss.beacon_int == 100 && bss.freq == 2462);
    expect("  security: WPA2-PSK + SAE, CCMP, MFP capable", bss.sec == WIFI_SEC_WPA2_PSK && (bss.akms & (1u << AKM_SAE)) && (bss.akms & (1u << AKM_PSK))
           && bss.pairwise == (1u << CIPHER_CCMP) && bss.group == CIPHER_CCMP && bss.mfpc && !bss.mfpr);
    expect("  HT / VHT / HE capabilities", bss.ht && bss.vht && bss.he && bss.nss == 2 && bss.wmm && bss.sae_h2e);
    expect("  rates and country", bss.nrates == 12 && bss.country[0] == 'D' && bss.country[1] == 'E');
    b[n - 30] = 200;                                        /* an element running past the end */
    expect("malformed beacon is rejected", wifi_parse_beacon(b, n - 20, &bss, 11, 0, -55, 1000) < 0);
    n = unhex("80000000ffffffffffff0211223344560211223344561000" "0000000000000000" "6400" "1100" "0000" "0104 82848b96" "030106"
              "dd160050f20101000050f20201000050f20201000050f202", b);
    expect("WPA1 (TKIP) network classified", wifi_parse_beacon(b, n, &bss, 6, 0, -70, 1000) == 0 && bss.sec == WIFI_SEC_WPA && bss.ssid_len == 0);
    n = unhex("80000000ffffffffffff0211223344570211223344571000" "0000000000000000" "6400" "0100" "00044f70656e" "01088c129824b048606c" "030124", b);
    expect("open 5 GHz network", wifi_parse_beacon(b, n, &bss, 36, 1, -60, 1000) == 0 && bss.sec == WIFI_SEC_OPEN && bss.band == 1 && bss.freq == 5180);
    n = unhex("80000000ffffffffffff0211223344580211223344581000" "0000000000000000" "6400" "1100" "0003456e74" "010182" "0301 01"
              "30140100000fac040100000fac040100000fac010000", b);
    expect("WPA2-Enterprise classified", wifi_parse_beacon(b, n, &bss, 1, 0, -60, 1000) == 0 && bss.sec == WIFI_SEC_ENTERPRISE);

    /* Ethernet <-> 802.11 */
    u8 eth[64], f[128], back[128], bssid[6] = { 2, 0x11, 0x22, 0x33, 0x44, 0x55 };
    int hl;
    unhex("ffffffffffff" "020000000001" "0806" "0001080006040001020000000001c0a80102000000000000c0a80101", eth);
    n = wifi_eth_to_80211(f, eth, 42, bssid, 1, 0, 0x123, 0, &hl);
    expect("Ethernet -> QoS data: header", n == 26 + 8 + 28 && hl == 26 && le16(f) == (FC_QOS_DATA | FC_TODS) && !memcmp(f + 4, bssid, 6)
           && !memcmp(f + 10, eth + 6, 6) && !memcmp(f + 16, eth, 6) && le16(f + 22) == 0x1230);
    expect("  LLC/SNAP + EtherType", !memcmp(f + 26, "\xaa\xaa\x03\x00\x00\x00\x08\x06", 8));
    int m = wifi_msdu_to_eth(back, sizeof back, eth, eth + 6, f + hl, n - hl);
    expect("  and back", m == 42 && !memcmp(back, eth, 42));
    put16(eth + 12, 0x8137);
    n = wifi_eth_to_80211(f, eth, 42, bssid, 0, 0, 1, 0, &hl);
    expect("IPX uses the bridge-tunnel header", hl == 24 && !memcmp(f + 24, "\xaa\xaa\x03\x00\x00\xf8\x81\x37", 8));
    m = wifi_msdu_to_eth(back, sizeof back, eth, eth + 6, f + hl, n - hl);
    expect("  and back", m == 42 && !memcmp(back, eth, 42));
    put16(eth + 12, 28);                                    /* 802.3 length + raw LLC */
    n = wifi_eth_to_80211(f, eth, 42, bssid, 0, 0, 1, 0, &hl);
    m = wifi_msdu_to_eth(back, sizeof back, eth, eth + 6, f + hl, n - hl);
    expect("802.3 length frames survive", n == 24 + 28 && m == 42 && !memcmp(back, eth, 42));

    /* A-MSDU: two subframes (the first padded), then the forged kind */
    u8 own[6] = { 2, 0, 0, 0, 0, 1 }, am[200];
    n = unhex("020000000001" "0211223344aa" "000a" "aaaa030000000800" "4500"
              "ffffffffffff" "0211223344bb" "000c" "aaaa030000000806" "00010800", am);
    eth_count = 0;
    expect("A-MSDU: two subframes", wifi_amsdu_split(am, n, own, bssid, eth_cb, NULL) == 2 && eth_count == 2 && eth_last_len == 18
           && eth_last[12] == 0x08 && eth_last[13] == 0x06);
    am[0] = 0x02; am[5] = 0x77;
    eth_count = 0;
    expect("A-MSDU: a subframe for someone else is skipped", wifi_amsdu_split(am, n, own, bssid, eth_cb, NULL) == 1);
    memcpy(am, "\xaa\xaa\x03\x00\x00\x00", 6);
    expect("A-MSDU: an MSDU dressed up as an A-MSDU is dropped", wifi_amsdu_split(am, n, own, bssid, eth_cb, NULL) < 0);
    am[12] = 0xff;
    expect("A-MSDU: truncated subframe", wifi_amsdu_split(am + 20, 30, own, bssid, eth_cb, NULL) <= 0);

    /* our association request for the transition network */
    wifi_dev dev;
    memset(&dev, 0, sizeof dev);
    memcpy(dev.mac, own, 6);
    dev.caps.ht = 1; dev.caps.ht_cap = 0x002C; dev.caps.ht_ampdu = 0x17; dev.caps.ht_mcs[0] = 0xff; dev.caps.ht_mcs[1] = 0xff;
    n = unhex("80000000ffffffffffff0211223344550211223344551000" "8877665544332211" "6400" "1104" "0007506f7274616c73" "010882848b960c121824" "03010b"
              "30140100000fac040100000fac040100000fac020000" "2d1aef0903ffff000000000000000000000000000000000000000000"
              "dd180050f2020101800003a4000027a4000042435e0062322f00", b);
    wifi_parse_beacon(b, n, &bss, 11, 0, -55, 1000);
    u8 rsn[64], req[400];
    int rl = wifi_build_rsn_ie(rsn, &bss, AKM_PSK, 0, NULL);
    expect("our RSN element", rl == 22 && !memcmp(rsn, "\x30\x14\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x04\x01\x00\x00\x0f\xac\x02\x00\x00", 22));
    n = wifi_build_assoc_req(req, &dev, &bss, rsn, rl, NULL, 0, 7);
    const u8 *ies = req + 28;
    expect("association request: SSID, rates, RSN, HT, WMM", le16(req) == FC_ASSOC_REQ && (le16(req + 24) & CAP_PRIVACY)
           && wifi_ie_find(ies, n - 28, IE_SSID) && wifi_ie_find(ies, n - 28, IE_RATES) && wifi_ie_find(ies, n - 28, IE_XRATES)
           && wifi_ie_find(ies, n - 28, IE_RSN) && wifi_ie_find(ies, n - 28, IE_HT_CAP) && wifi_ie_find_vendor(ies, n - 28, 0x0050F202));
    expect("channel <-> frequency", wifi_chan_to_freq(1, 0) == 2412 && wifi_chan_to_freq(14, 0) == 2484 && wifi_chan_to_freq(36, 1) == 5180
           && wifi_chan_to_freq(1, 2) == 5955 && wifi_freq_to_chan(5745, NULL) == 149 && wifi_signal_percent(-75) == 50);
}

/* ---- the supplicant against a scripted authenticator (same code base; the
 * independent check is simap.py) ---------------------------------------------- */
static void test_bip(void)
{
    u8 f[128], igtk[16];
    aes_key k;
    memset(igtk, 0x42, 16);
    aes_setkey(&k, igtk, 16);
    int n = unhex("c0000000ffffffffffff021122334455021122334455" "0000" "0700", f);
    bip_protect(&k, f, &n, 5, 4);
    u64 ipn; int kid;
    expect("BIP: MMIE verifies", n == 26 + 18 && bip_verify(&k, f, n, &ipn, &kid) && ipn == 5 && kid == 4);
    f[24] ^= 1;
    expect("BIP: changed reason code is detected", !bip_verify(&k, f, n, &ipn, &kid));
}


/* IEEE Std 802.11-2020 Annex J.10, the SAE test vector. NOT typed from memory: the bytes were
 * taken by a script from hostap 2.10's src/common/common_module_tests.c (sae_tests(), which
 * cites J.10; BSD licence - only the published numbers are used here). Hunting-and-pecking:
 * password "mekmitasdigoat", the two MAC addresses, the private values rand and mask -> our
 * commit message (group 19, scalar, element), then the peer's commit -> KCK, PMK, PMKID.
 * Hash-to-element: SSID "byteme", password identifier "psk4internet" -> PT -> PWE for the
 * second pair of addresses. */
static void test_sae_j10(void)
{
    u8 a1[6], a2[6], rnd[32], mask[32], want[98], peer[98], out[200], a1b[6], a2b[6], pt[65], pwe[65], x[64];
    sae_ctx c;
    unhex("4d3f2fffe387", a1); unhex("a5d8aa958e3c", a2); unhex("00095b66ec1e", a1b); unhex("000b6bd90246", a2b);
    unhex("992465fd3daa3c60aa6565b7f62a2a7f2e12dd12f198faf4fbed89d7ff1ace94", rnd);
    unhex("9507a90f777a044d6a0830b91ea3d5dd70bece44e1acffb86983b5e1bf9fb322", mask);
    unhex("13002e2c0f0db52440ad146d967114ce005ce1eab0aa2c2e5c2871b774f6c257"
        "5c65d5ad9e00829707aa36ba8b859738fc961d08243505f47c035376d7ac4bc8"
        "d7b95083bf43827d0fc31ed778dd3671fd21a46d1091d64b6f9a1e1272621325"
        "dbe1", want);
    unhex("1300591b96f3397fb945100848e7b550543b6720d88337ee93fc49fd6df7e08b"
        "5223e71b9bb048d3873f20556953a96c91536fd8ee6ca9b4a68a148b056a909b"
        "e03e83ae208f60f8ef5537858074db06687032399862999b511e0a1552a5fea3"
        "17c2", peer);
    sae_test_rand = rnd; sae_test_mask = mask;
    expect("SAE J.10: PWE by hunting and pecking found", sae_init(&c, a1, a2, "mekmitasdigoat", (const u8 *)"byteme", 6, 0) == 0);
    int n = sae_build_commit(&c, out);
    checks++;
    if (n != 98 || memcmp(out, want, 98)) { fails++; printf("FAIL SAE J.10: commit message\n  got  "); puthex(out, n); }
    else printf("ok   SAE J.10: our commit message (scalar and element) is the standard's, byte for byte\n");
    expect("SAE J.10: the peer's commit is accepted", sae_rx_commit(&c, peer, 98) == 0);
    check("SAE J.10: KCK", c.kck, "1e733f6d9bd53256287304338831b09a39406d121017073a5c30db36f36cb81a");
    check("SAE J.10: PMK", c.pmk, "4e4dfab1a2dd8ac1a91790f953faaa452ae5c6873ab75b63605ba663f8a7fe59");
    u8 id[32]; memcpy(id, c.pmkid, 16); memset(id + 16, 0, 16);
    check("SAE J.10: PMKID", id, "8747a600eea3f9f22475df58ca1e5498" "00000000000000000000000000000000");
    sae_test_rand = sae_test_mask = NULL;
    expect("SAE J.10: PT by hash-to-element (SSWU) derived", sae_derive_pt_h2e((const u8 *)"byteme", 6, "mekmitasdigoat", "psk4internet", pt) == 0);
    expect("SAE J.10: PWE from PT derived", sae_derive_pwe_h2e(pt, a1b, a2b, pwe) == 0);
    memcpy(x, pwe + 1, 64);
    check("SAE J.10: H2E PWE x", x, "c93049b9e64000f848201649e999f2b5c22dea69b5632c9df4d633b8aa1f6c1e");
    check("SAE J.10: H2E PWE y", x + 32, "73634e94b53d82e7383a8d258199d9dc1a5ee8269d060382ccbf33e614ff59a0");
}

static void test_regulatory(void)
{
    expect("regulatory: 2.4 GHz 1 and 11 active, 12 and 13 listen only, 14 not used",
           wifi_regulatory_flags(1, 0) == 0 && wifi_regulatory_flags(11, 0) == 0 && wifi_regulatory_flags(12, 0) == WIFI_CHAN_PASSIVE &&
           wifi_regulatory_flags(13, 0) == WIFI_CHAN_PASSIVE && wifi_regulatory_flags(14, 0) < 0 && wifi_regulatory_flags(0, 0) < 0);
    expect("regulatory: 5 GHz 36-48 and 149-165 passive until an AP is heard",
           wifi_regulatory_flags(36, 1) == (WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT) && wifi_regulatory_flags(48, 1) == (WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT) &&
           wifi_regulatory_flags(149, 1) == (WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT) && wifi_regulatory_flags(165, 1) == (WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT));
    int dfs = 1;
    for (int c = 52; c <= 144; c += 4) { if (c > 64 && c < 100) continue; if (wifi_regulatory_flags(c, 1) != (WIFI_CHAN_PASSIVE | WIFI_CHAN_DFS)) dfs = 0; }
    expect("regulatory: every DFS channel (52-64, 100-144) is passive for ever", dfs);
    expect("regulatory: 68-96, 169-181 and odd numbers are not used; 6 GHz listen only",
           wifi_regulatory_flags(68, 1) < 0 && wifi_regulatory_flags(96, 1) < 0 && wifi_regulatory_flags(169, 1) < 0 && wifi_regulatory_flags(181, 1) < 0 &&
           wifi_regulatory_flags(37, 1) < 0 && wifi_regulatory_flags(1, 2) == WIFI_CHAN_PASSIVE && wifi_regulatory_flags(1, 3) < 0);
    wifi_caps c;
    memset(&c, 0, sizeof c);
    static const u8 ch[] = { 1, 14, 36, 40, 52, 149, 173 };
    for (int i = 0; i < 7; i++) { c.chans[i].chan = ch[i]; c.chans[i].band = ch[i] > 14; }
    c.chans[3].flags = WIFI_CHAN_PASSIVE;                    /* the device itself says: 40 is passive */
    c.n_chans = 7;
    wifi_regulatory_apply(&c);
    expect("regulatory: a device's channel list is filtered (14 and 173 go) and flagged; the device's own passive flag stays, without the hint",
           c.n_chans == 5 && c.chans[0].chan == 1 && c.chans[0].flags == 0 && c.chans[1].chan == 36 && c.chans[1].flags == (WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT) &&
           c.chans[2].chan == 40 && c.chans[2].flags == WIFI_CHAN_PASSIVE && c.chans[3].chan == 52 && (c.chans[3].flags & WIFI_CHAN_DFS) && c.chans[4].chan == 149);
}

/* ---- oracle mode for crosscheck.py ----------------------------------------------- */
static int oracle(void)
{
    static char line[20000];
    static u8 a[8][4096]; int al[8];
    while (fgets(line, sizeof line, stdin)) {
        char *tok[10]; int nt = 0;
        for (char *p = strtok(line, " \n"); p && nt < 10; p = strtok(NULL, " \n")) tok[nt++] = p;
        if (!nt) continue;
        for (int i = 1; i < nt && i <= 8; i++) al[i - 1] = !strcmp(tok[i], "-") ? 0 : unhex(tok[i], a[i - 1]);
        if (!strcmp(tok[0], "pmk")) { u8 o[32]; a[0][al[0]] = 0; wpa_psk_to_pmk((char *)a[0], a[1], al[1], o); puthex(o, 32); }
        else if (!strcmp(tok[0], "ptk")) {          /* pmk aa spa anonce snonce akm */
            wpa_ptk p; wpa_derive_ptk(a[0], al[0], a[1], a[2], a[3], a[4], a[5][0], &p); puthex((u8 *)&p, 48);
        } else if (!strcmp(tok[0], "mic")) {        /* kck ver frame */
            u8 m[16]; wpa_eapol_mic(a[0], a[1][0], a[2], al[2], m); puthex(m, 16);
        } else if (!strcmp(tok[0], "ccmp")) {       /* tk pn(6, big-endian) hdrlen frame */
            aes_key k; aes_setkey(&k, a[0], 16);
            u64 pn = 0; for (int i = 0; i < 6; i++) pn = pn << 8 | a[1][i];
            int n = ccmp_encrypt(&k, a[3], al[3], a[2][0], pn, 0); puthex(a[3], n);
        } else if (!strcmp(tok[0], "unccmp")) {     /* tk hdrlen frame */
            aes_key k; aes_setkey(&k, a[0], 16);
            u64 pn; int n = ccmp_decrypt(&k, a[2], al[2], a[1][0], &pn);
            if (n < 0) printf("bad\n"); else { printf("%012llx ", (unsigned long long)pn); puthex(a[2], n); }
        } else if (!strcmp(tok[0], "cmac")) { aes_key k; u8 m[16]; aes_setkey(&k, a[0], 16); aes_cmac(&k, a[1], (size_t)al[1], m); puthex(m, 16); }
        else if (!strcmp(tok[0], "wrap")) { aes_key k; u8 o[600]; aes_setkey(&k, a[0], 16); int n = aes_wrap(&k, a[1], al[1], o); puthex(o, n); }
        else if (!strcmp(tok[0], "unwrap")) { aes_key k; u8 o[600]; aes_setkey(&k, a[0], 16); if (aes_unwrap(&k, a[1], al[1], o) < 0) printf("bad\n"); else puthex(o, al[1] - 8); }
        else if (!strcmp(tok[0], "bip")) {          /* igtk ipn(6 BE) frame */
            aes_key k; aes_setkey(&k, a[0], 16);
            u64 pn = 0; for (int i = 0; i < 6; i++) pn = pn << 8 | a[1][i];
            int n = al[2]; bip_protect(&k, a[2], &n, pn, 4); puthex(a[2], n);
        } else if (!strcmp(tok[0], "sae_hnp")) {    /* a1 a2 password */
            u8 p[65]; a[2][al[2]] = 0; if (sae_derive_pwe_hnp(a[0], a[1], (char *)a[2], p) < 0) printf("bad\n"); else puthex(p + 1, 64);
        } else if (!strcmp(tok[0], "sae_pt")) {     /* ssid password */
            u8 p[65]; a[1][al[1]] = 0; if (sae_derive_pt_h2e(a[0], al[0], (char *)a[1], NULL, p) < 0) printf("bad\n"); else puthex(p + 1, 64);
        } else if (!strcmp(tok[0], "sae_h2e")) {    /* ssid password a1 a2 */
            u8 pt[65], p[65]; a[1][al[1]] = 0;
            if (sae_derive_pt_h2e(a[0], al[0], (char *)a[1], NULL, pt) < 0 || sae_derive_pwe_h2e(pt, a[2], a[3], p) < 0) printf("bad\n"); else puthex(p + 1, 64);
        } else if (!strcmp(tok[0], "sae")) {        /* own peer password rand mask h2e ssid peer_commit(scalar+element) -> scalar element kck pmk */
            sae_ctx c; a[2][al[2]] = 0;
            sae_test_rand = a[3]; sae_test_mask = a[4];
            if (sae_init(&c, a[0], a[1], (char *)a[2], a[6], al[6], a[5][0]) < 0) { printf("bad\n"); fflush(stdout); continue; }
            u8 body[200]; body[0] = 19; body[1] = 0; memcpy(body + 2, a[7], 96);
            if (sae_rx_commit(&c, body, 98) < 0) { printf("bad\n"); fflush(stdout); continue; }
            u8 conf[40]; sae_build_confirm(&c, conf);
            for (int i = 0; i < 32; i++) printf("%02x", c.own_scalar[i]);
            printf(" "); for (int i = 0; i < 64; i++) printf("%02x", c.own_elem[i]);
            printf(" "); for (int i = 0; i < 32; i++) printf("%02x", c.kck[i]);
            printf(" "); for (int i = 0; i < 32; i++) printf("%02x", c.pmk[i]);
            printf(" "); for (int i = 0; i < 34; i++) printf("%02x", conf[i]);
            printf("\n");
        } else printf("?\n");
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--oracle")) return oracle();
    test_pmk(); test_prf(); test_ccm(); test_ccmp(); test_wrap_cmac(); test_bip(); test_sae_j10(); test_regulatory(); test_frames();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
