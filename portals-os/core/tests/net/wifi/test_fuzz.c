/*
 * test_fuzz.c - hostile radio data against the 802.11 stack, under
 * AddressSanitizer and UBSan (tests/net/wifi/run.sh). Everything a Wi-Fi card
 * receives is written by strangers, so every parser is fed
 *   - random bytes, and valid frames with random damage (bit flips, wrong
 *     element lengths, truncation at every length, appended garbage),
 *   - in exactly sized heap blocks (one byte too far = an ASan report; inside
 *     wifi_rx the tail of its buffer is poisoned for the same effect),
 * through the pure parsers (beacons, elements, RSN, A-MSDU, LLC), the
 * supplicant (EAPOL-Key frames, also correctly MIC'ed and key-wrapped ones
 * with damaged contents: a hostile AP that knows the passphrase), SAE
 * (commit / confirm bodies) and the whole station in every state (management
 * frames of all subtypes, action frames, control frames, data frames that are
 * correctly encrypted but contain garbage, block ack sessions).
 * A pass = no crash, no sanitizer report, and the station still works after.
 * usage: test_fuzz [iterations] [seed]
 */
#include "../../../net/wifi/ieee80211.h"

extern u64 host_now;
static u32 rs = 1;
static u32 rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static int rn(int n) { return n > 0 ? (int)(rnd() % (u32)n) : 0; }

/* ---- a device that swallows everything ---- */
static wifi_dev dev;
static u32 tx_count;
static int op_set_channel(wifi_dev *d, int c, int b) { (void)d; (void)c; (void)b; return 0; }
static int op_join(wifi_dev *d, const wifi_bss *b) { (void)d; (void)b; return 0; }
static int op_set_assoc(wifi_dev *d, const wifi_bss *b, int a, u16 aid) { (void)d; (void)b; (void)a; (void)aid; return 0; }
static int op_leave(wifi_dev *d) { (void)d; return 0; }
static int op_tx(wifi_dev *d, const u8 *f, int len, u32 fl) { (void)d; (void)fl; if (len < 10 || len > WIFI_FRAME_MAX + 32) abort(); volatile u8 x = f[len - 1]; (void)x; tx_count++; return 0; }
static int op_ampdu(wifi_dev *d, int tid, int start, u16 ssn, int n) { (void)d; (void)tid; (void)start; (void)ssn; (void)n; return rn(8) ? 0 : -1; }
static wifi_ops ops = { NULL, op_set_channel, op_join, op_set_assoc, op_leave, op_tx, NULL, NULL, NULL, NULL, op_ampdu };

static const u8 BSSID[6] = { 0x02, 0xAA, 0, 0, 0, 0x02 }, MAC[6] = { 0x02, 0x50, 0x4F, 0x52, 0x54, 0x01 }, BC[6] = { 255, 255, 255, 255, 255, 255 };
static u8 TK[16], GTK[16], IGTK[16], PMK[32];
static aes_key tk, gtk, igtk;

/* ---- mutation ---- */
static int mutate(u8 *f, int len, int max)
{
    int n = 1 + rn(4);
    while (n--) {
        switch (rn(8)) {
        case 0: if (len) f[rn(len)] ^= (u8)(1u << rn(8)); break;
        case 1: if (len) f[rn(len)] = (u8)rnd(); break;
        case 2: if (len) f[rn(len)] = (u8)(rn(2) ? 0xFF : 0); break;
        case 3: len = rn(len + 1); break;                                    /* truncate */
        case 4: { int k = rn(40); while (k-- && len < max) f[len++] = (u8)rnd(); break; }   /* garbage behind */
        case 5: if (len > 26) { int o = 24 + rn(len - 24); f[o] = (u8)(rn(3) ? rnd() : 255); } break;   /* likely an element length */
        case 6: if (len > 4) { int a = rn(len), b = rn(len), k = rn(16); for (int i = 0; i < k && a + i < len && b + i < len; i++) f[a + i] = f[b + i]; } break;
        case 7: if (len > 30 && len + 2 < max) { int o = 24 + rn(len - 24); memmove(f + o + 2, f + o, (size_t)(len - o)); f[o] = (u8)rnd(); f[o + 1] = (u8)rn(3); len += 2; } break;
        }
    }
    return len;
}

/* call fn with an exactly sized heap copy */
#define EXACT(buf, len, call) do { u8 *x_ = malloc((size_t)(len) ? (size_t)(len) : 1); memcpy(x_, buf, (size_t)(len)); { u8 *p = x_; (void)p; call; } free(x_); } while (0)

/* ---- valid frames to start from ---- */
static int put_ie(u8 *p, u8 id, const void *d, int n) { p[0] = id; p[1] = (u8)n; memcpy(p + 2, d, (size_t)n); return n + 2; }
static int make_beacon(u8 *f, int kind, int variant)
{
    static const u8 rates[] = { 0x82, 0x84, 0x8B, 0x96, 0x24, 0x30, 0x48, 0x6C }, xr[] = { 0x0C, 0x12, 0x18, 0x60, 0xFB };
    static const u8 rsn2[] = { 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x00 };
    static const u8 rsn3[] = { 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 2, 0, 0x00, 0x0F, 0xAC, 8, 0x00, 0x0F, 0xAC, 2, 0xCC, 0x00, 0, 0, 0x00, 0x0F, 0xAC, 6 };
    static const u8 wpa1[] = { 0x00, 0x50, 0xF2, 1, 1, 0, 0x00, 0x50, 0xF2, 2, 1, 0, 0x00, 0x50, 0xF2, 2, 1, 0, 0x00, 0x50, 0xF2, 2 };
    static const u8 wmm[] = { 0x00, 0x50, 0xF2, 2, 1, 1, 0x80, 0, 3, 0xA4, 0, 0, 0x27, 0xA4, 0, 0, 0x42, 0x43, 0x5E, 0, 0x62, 0x32, 0x2F, 0 };
    u8 ht[26] = { 0x2C, 0x00, 0x17, 0xFF, 0xFF }, htop[22] = { 6, 5 }, vht[12] = { 0xB2, 0x01, 0x80, 0x33, 0xFA, 0xFF }, vhtop[5] = { 1, 42 }, he[30] = { IE_EXT_HE_CAP, 1, 2, 3 }, tim[4] = { 0, 2, 0, 0 };
    int n = wifi_build_hdr(f, (u16)kind, kind == FC_BEACON ? BC : MAC, BSSID, BSSID, 77);
    memset(f + n, 0x11, 8); n += 8;
    wle16(f + n, 100); n += 2; wle16(f + n, (u16)(0x0401 | (variant ? 0x10 : 0))); n += 2;
    n += put_ie(f + n, IE_SSID, "FuzzNet", 7);
    n += put_ie(f + n, IE_RATES, rates, 8);
    u8 ch = 6; n += put_ie(f + n, IE_DS, &ch, 1);
    n += put_ie(f + n, IE_TIM, tim, 4);
    n += put_ie(f + n, IE_COUNTRY, "DE \x01\x0D\x14", 6);
    n += put_ie(f + n, IE_XRATES, xr, 5);
    if (variant == 1) n += put_ie(f + n, IE_RSN, rsn2, sizeof rsn2);
    if (variant == 2) { n += put_ie(f + n, IE_RSN, rsn3, sizeof rsn3); u8 x = 0x20; n += put_ie(f + n, IE_RSNX, &x, 1); }
    if (variant == 3) n += put_ie(f + n, IE_VENDOR, wpa1, sizeof wpa1);
    n += put_ie(f + n, IE_HT_CAP, ht, 26); n += put_ie(f + n, IE_HT_OP, htop, 22);
    n += put_ie(f + n, IE_VHT_CAP, vht, 12); n += put_ie(f + n, IE_VHT_OP, vhtop, 5);
    n += put_ie(f + n, IE_EXT, he, 30);
    n += put_ie(f + n, IE_VENDOR, wmm, sizeof wmm);
    return n;
}

static void eth_sink(void *ctx, const u8 *e, int len) { (void)ctx; if (len < 14) abort(); volatile u8 x = e[len - 1]; (void)x; }

static void fuzz_parsers(int iters)
{
    u8 f[1200];
    for (int it = 0; it < iters; it++) {
        int n;
        if (rn(8) == 0) { n = rn(300); for (int i = 0; i < n; i++) f[i] = (u8)rnd(); }
        else { n = make_beacon(f, rn(2) ? FC_BEACON : FC_PROBE_RESP, rn(4)); n = mutate(f, n, sizeof f); }
        wifi_bss b;
        EXACT(f, n, {
            wifi_parse_beacon(p, n, &b, rn(3) ? 0 : 6, 0, -50, 1);
            if (n > 36) {
                const u8 *e;
                for (int id = 0; id < 256; id += 1 + rn(5)) { e = wifi_ie_find(p + 36, n - 36, (u8)id); if (e && (e < p + 36 || e + 2 + e[1] > p + n)) abort(); }
                e = wifi_ie_find_vendor(p + 36, n - 36, 0x0050F201); if (e && e + 2 + e[1] > p + n) abort();
                e = wifi_ie_find_ext(p + 36, n - 36, IE_EXT_HE_CAP); if (e && e + 2 + e[1] > p + n) abort();
            }
        });
        if (b.ssid_len > WIFI_SSID_MAX || b.rsn_ie_len > WIFI_IE_MAX || b.nrates > 16 || b.rsnxe_len > 8) abort();
        /* RSN element bodies */
        u32 pw, akms; u8 grp, gm; u16 caps;
        int rl = rn(60);
        u8 r[64];
        static const u8 good[] = { 1, 0, 0x00, 0x0F, 0xAC, 4, 2, 0, 0x00, 0x0F, 0xAC, 4, 0x00, 0x0F, 0xAC, 2, 1, 0, 0x00, 0x0F, 0xAC, 2, 0x0C, 0x00, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x00, 0x0F, 0xAC, 6 };
        if (rn(2)) { memcpy(r, good, sizeof good); rl = mutate(r, sizeof good, sizeof r); } else for (int i = 0; i < rl; i++) r[i] = (u8)rnd();
        EXACT(r, rl, wifi_parse_rsn(p, rl, rn(2), &pw, &grp, &akms, &caps, &gm));
        /* A-MSDU bodies and single MSDUs */
        int al = rn(400);
        for (int i = 0; i < al; i++) f[i] = (u8)rnd();
        if (al >= 14 && rn(2)) { memcpy(f, MAC, 6); memcpy(f + 6, BSSID, 6); f[12] = 0; f[13] = (u8)rn(al); }
        EXACT(f, al, wifi_amsdu_split(p, al, MAC, BSSID, eth_sink, NULL));
        u8 eth[1600];
        EXACT(f, al, { int k = wifi_msdu_to_eth(eth, rn(2) ? (int)sizeof eth : rn(64), BSSID, MAC, p, al); if (k > (int)sizeof eth) abort(); });
        EXACT(f, al, wifi_hdrlen(p, al));
    }
}

/* ---- the supplicant: EAPOL-Key frames ---- */
static int make_key_frame(u8 *e, u16 info, const u8 *replay, const u8 *nonce, const u8 *kd, int kdlen)
{
    memset(e, 0, 99);
    e[0] = 2; e[1] = 3; e[4] = 2;
    e[5] = (u8)(info >> 8); e[6] = (u8)info; e[8] = 16;
    memcpy(e + 9, replay, 8); memcpy(e + 17, nonce, 32);
    e[97] = (u8)(kdlen >> 8); e[98] = (u8)kdlen;
    if (kdlen) memcpy(e + 99, kd, (size_t)kdlen);
    int n = 99 + kdlen;
    e[2] = (u8)((n - 4) >> 8); e[3] = (u8)(n - 4);
    return n;
}

static void fuzz_supplicant(int iters)
{
    static const u8 rsn2[] = { IE_RSN, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x00 };
    u8 e[700], out[400], anonce[32], replay[8] = { 0 }, kd[400], wrapped[420];
    for (int it = 0; it < iters; it++) {
        wpa_sm s;
        int akm = rn(3) == 0 ? AKM_PSK_SHA256 : rn(2) ? AKM_SAE : AKM_PSK, ver = akm == AKM_PSK ? 2 : akm == AKM_SAE ? 0 : 3;
        wpa_sm_start(&s, PMK, 32, BSSID, MAC, akm, akm != AKM_PSK, rsn2, sizeof rsn2, rsn2, sizeof rsn2);
        for (int i = 0; i < 32; i++) anonce[i] = (u8)rnd();
        /* message 1, sometimes damaged */
        replay[7]++;
        int n = make_key_frame(e, (u16)(0x0088 | ver), replay, anonce, NULL, 0);
        if (rn(3) == 0) n = mutate(e, n, sizeof e);
        int r;
        EXACT(e, n, r = wpa_rx_eapol(&s, p, n, out, sizeof out));
        if (r > (int)sizeof out) abort();
        if (r <= 0 || !s.tptk_valid) continue;
        /* message 3 with the right MIC and key wrap around damaged key data: what an AP that knows the PSK could send */
        int kl = 0;
        memcpy(kd, rsn2, sizeof rsn2); kl = sizeof rsn2;
        static const u8 gtk_kde[] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 1, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        static const u8 igtk_kde[] = { 0xDD, 28, 0x00, 0x0F, 0xAC, 9, 4, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        memcpy(kd + kl, gtk_kde, sizeof gtk_kde); kl += sizeof gtk_kde;
        if (akm != AKM_PSK) { memcpy(kd + kl, igtk_kde, sizeof igtk_kde); kl += sizeof igtk_kde; }
        if (rn(4)) kl = mutate(kd, kl, 300);
        kd[kl++] = 0xDD;
        while (kl % 8 || kl < 16) kd[kl++] = 0;
        aes_key kek;
        aes_setkey(&kek, s.tptk.kek, 16);
        aes_wrap(&kek, kd, kl, wrapped);
        replay[7]++;
        n = make_key_frame(e, (u16)(0x13C8 | ver), replay, anonce, wrapped, kl + 8);
        if (rn(6) == 0) n = mutate(e, n, sizeof e);
        else if (rn(6) == 0) e[97 + rn(2)] = (u8)rnd();                      /* a key data length that lies */
        memset(e + 81, 0, 16);
        u8 mic[16];
        if (n >= 99) { wpa_eapol_mic(s.tptk.kck, ver, e, n, mic); memcpy(e + 81, mic, 16); }
        EXACT(e, n, r = wpa_rx_eapol(&s, p, n, out, sizeof out));
        if (r > (int)sizeof out || s.gtk_len > 32) abort();
        /* then a group message, also wrapped and MIC'ed */
        if (s.state == WPA_DONE) {
            kl = sizeof gtk_kde; memcpy(kd, gtk_kde, kl);
            kl = mutate(kd, kl, 200); kd[kl++] = 0xDD; while (kl % 8 || kl < 16) kd[kl++] = 0;
            aes_setkey(&kek, s.ptk.kek, 16);
            aes_wrap(&kek, kd, kl, wrapped);
            replay[7]++;
            n = make_key_frame(e, (u16)(0x1380 | ver), replay, anonce, wrapped, kl + 8);
            memset(e + 81, 0, 16);
            wpa_eapol_mic(s.ptk.kck, ver, e, n, mic); memcpy(e + 81, mic, 16);
            EXACT(e, n, r = wpa_rx_eapol(&s, p, n, out, sizeof out));
            if (r > (int)sizeof out || s.gtk_len > 32) abort();
        }
    }
}

static void fuzz_sae(int iters)
{
    sae_ctx c;
    u8 body[300], peer_commit[200];
    /* a valid commit from a second instance to start from */
    sae_ctx ap;
    if (sae_init(&ap, BSSID, MAC, "fuzzpassword", (const u8 *)"FuzzNet", 7, 1) < 0) abort();
    int pcl = sae_build_commit(&ap, peer_commit);
    for (int it = 0; it < iters; it++) {
        int h2e = it & 1;
        if (it < 2 || rn(50) == 0) { if (sae_init(&c, MAC, BSSID, "fuzzpassword", (const u8 *)"FuzzNet", 7, h2e) < 0) abort(); sae_build_commit(&c, body); }
        int n;
        if (rn(4) == 0) { n = rn(200); for (int i = 0; i < n; i++) body[i] = (u8)rnd(); }
        else { memcpy(body, peer_commit, (size_t)pcl); n = mutate(body, pcl, sizeof body); }
        EXACT(body, n, sae_rx_commit(&c, p, n));
        n = rn(80); for (int i = 0; i < n; i++) body[i] = (u8)rnd();
        EXACT(body, n, sae_rx_confirm(&c, p, n));
    }
    /* the special values a commit must not have: zero / n / over-n scalars, the point at infinity, points off the curve */
    static const char *bad[] = { "0000000000000000000000000000000000000000000000000000000000000000", "0000000000000000000000000000000000000000000000000000000000000001",
        "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551", "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff" };
    for (int i = 0; i < 4; i++) {
        memcpy(body, peer_commit, (size_t)pcl);
        for (int j = 0; j < 32; j++) { unsigned v; sscanf(bad[i] + 2 * j, "%2x", &v); body[2 + j] = (u8)v; }
        if (sae_init(&c, MAC, BSSID, "fuzzpassword", (const u8 *)"FuzzNet", 7, 1) < 0) abort();
        sae_build_commit(&c, peer_commit + 100 > peer_commit ? (u8[200]){ 0 } : NULL);
        if (sae_rx_commit(&c, body, pcl) == 0) { printf("FAIL SAE accepted the forbidden scalar %s\n", bad[i]); exit(1); }
    }
    memcpy(body, peer_commit, (size_t)pcl); memset(body + 34, 0, 64);
    if (sae_rx_commit(&c, body, pcl) == 0) { printf("FAIL SAE accepted the element (0, 0)\n"); exit(1); }
    memcpy(body, peer_commit, (size_t)pcl); body[97] ^= 1;
    if (sae_rx_commit(&c, body, pcl) == 0) { printf("FAIL SAE accepted a point that is not on the curve\n"); exit(1); }
    /* reflection: our own commit sent back to us */
    if (sae_init(&c, MAC, BSSID, "fuzzpassword", (const u8 *)"FuzzNet", 7, 1) < 0) abort();
    int ol = sae_build_commit(&c, body);
    if (sae_rx_commit(&c, body, ol) == 0) { printf("FAIL SAE accepted its own commit reflected back\n"); exit(1); }
}

/* ---- the whole station ---- */
static void put_state(int state, int akm, int mfp)
{
    dev.state = state; dev.akm = akm; dev.mfp = mfp;
    dev.have_prof = 1; dev.auto_reconnect = 0;
    memset(&dev.bss, 0, sizeof dev.bss);
    memcpy(dev.bss.bssid, BSSID, 6); memcpy(dev.bss.ssid, "FuzzNet", 7); dev.bss.ssid_len = 7; dev.bss.channel = 6; dev.bss.ht = 1; dev.bss.wmm = 1;
    dev.bss.sec = akm ? WIFI_SEC_WPA2_PSK : WIFI_SEC_OPEN; dev.bss.capab = CAP_ESS;
    dev.timer_at = host_now + 1000; dev.last_beacon = dev.last_rx = host_now;
    dev.aid = 1;
    if (state >= WIFI_CONNECTED && akm) {
        memset(&dev.ptk, 0, sizeof dev.ptk); dev.ptk.aes = tk; dev.ptk.valid = 1;
        memset(dev.gtk, 0, sizeof dev.gtk); dev.gtk[1].aes = gtk; dev.gtk[1].valid = 1; dev.gtk[1].keyid = 1;
        memset(dev.igtk, 0, sizeof dev.igtk); dev.igtk[0].aes = igtk; dev.igtk[0].valid = 1; dev.igtk[0].keyid = 4;
        dev.keys_installed = 1;
    }
    if (state == WIFI_HANDSHAKE || (state == WIFI_CONNECTED && akm)) {
        static const u8 rsn2[] = { IE_RSN, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x00 };
        wpa_sm_start(&dev.wpa, PMK, 32, BSSID, MAC, akm, mfp, rsn2, sizeof rsn2, rsn2, sizeof rsn2);
    }
    if (state == WIFI_AUTHENTICATING && akm == AKM_SAE) {
        if (!dev.sae) dev.sae = kmalloc(sizeof *dev.sae);
        if (sae_init(dev.sae, MAC, BSSID, "fuzzpassword", (const u8 *)"FuzzNet", 7, 1) < 0) abort();
        u8 b[200]; sae_build_commit(dev.sae, b);
        dev.auth_trans = 1 + rn(2);
    }
}

static u64 pn_next = 1, gpn_next = 1, ipn_next = 1;
static u16 sn_next;
static int make_station_frame(u8 *f, int max)
{
    static const u16 kinds[] = { FC_ASSOC_REQ, FC_ASSOC_RESP, FC_REASSOC_RESP, FC_PROBE_REQ, FC_PROBE_RESP, FC_BEACON, FC_DISASSOC, FC_AUTH, FC_DEAUTH, FC_ACTION, 0x00E0, 0x0060,
                                 FC_ACTION, FC_ACTION, FC_AUTH, FC_ASSOC_RESP };
    int n, c = rn(100);
    if (c < 12) return make_beacon(f, rn(2) ? FC_BEACON : FC_PROBE_RESP, rn(4));
    if (c < 45) {                                                           /* management */
        u16 k = kinds[rn(16)];
        n = wifi_build_hdr(f, k, rn(8) ? MAC : BC, BSSID, BSSID, (u16)rn(4096));
        int bl = rn(60);
        if (k == FC_AUTH) { wle16(f + n, (u16)(rn(2) ? 3 : 0)); wle16(f + n + 2, (u16)(1 + rn(2))); wle16(f + n + 4, (u16)(rn(4) ? 0 : rn(130))); n += 6; if (rn(2)) { f[n++] = 19; f[n++] = 0; bl = 96; } }
        else if (k == FC_ASSOC_RESP || k == FC_REASSOC_RESP) { wle16(f + n, 0x0411); wle16(f + n + 2, (u16)(rn(4) ? 0 : rn(60))); wle16(f + n + 4, (u16)(0xC000 | rn(2008))); n += 6; }
        else if (k == FC_ACTION) {
            static const u8 cats[] = { 3, 3, 3, 8, 8, 0, 4, 7, 10, 127 };
            f[n++] = cats[rn(10)]; f[n++] = (u8)rn(4); f[n++] = (u8)rnd();
            if (f[24] == 3 && f[25] == 0) { wle16(f + n, (u16)(2 | rn(16) << 2 | rn(1024) << 6)); wle16(f + n + 2, 0); wle16(f + n + 4, (u16)(rn(4096) << 4)); n += 6; bl = rn(4); }
            if (f[24] == 3 && f[25] == 2) { f[n - 1] = 0; n--; wle16(f + n, (u16)(0x0800 | rn(16) << 12)); wle16(f + n + 2, 1); n += 4; bl = 0; }
        }
        else if (k == FC_DEAUTH || k == FC_DISASSOC) { wle16(f + n, (u16)rn(70)); n += 2; bl = rn(3) ? 0 : rn(20); }
        for (int i = 0; i < bl; i++) f[n++] = (u8)rnd();
        if (rn(3) == 0 && dev.keys_installed) {                              /* protected (the way PMF wants it) */
            if (f[4] & 1) bip_protect(&igtk, f, &n, ipn_next++, 4);
            else { f[1] |= 0x40; n = ccmp_encrypt(&tk, f, n, 24, pn_next++, 0); }
        } else if (rn(10) == 0) f[1] |= 0x40;
        return n;
    }
    if (c < 52) {                                                           /* control: BlockAckReq and others */
        wle16(f, (u16)(rn(3) ? FC_BAR : 0x0004 | rn(16) << 4)); wle16(f + 2, 0);
        memcpy(f + 4, MAC, 6); memcpy(f + 10, BSSID, 6);
        wle16(f + 16, (u16)(rn(8) << 12 | (rn(4) ? 4 : rn(16)))); wle16(f + 18, (u16)(rn(2) ? (u32)(sn_next + rn(80)) << 4 : rnd()));
        return 16 + rn(6);
    }
    /* data: correct header, correct encryption, hostile contents */
    int group = rn(6) == 0, qos = !group && rn(4), tid = rn(4) ? 0 : rn(16);
    u16 fc = (u16)((qos ? FC_QOS_DATA : FC_DATA) | FC_FROMDS | (rn(20) ? 0 : FC_RETRY) | (rn(40) ? 0 : FC_MOREFRAG) | (rn(40) ? 0 : FC_ORDER));
    if (rn(30) == 0) fc |= 0x0040;                                           /* null */
    sn_next = (u16)((sn_next + (rn(6) ? 1 : rn(200))) & 0xFFF);
    u16 sn = rn(5) ? sn_next : (u16)((sn_next - rn(70)) & 0xFFF);
    n = wifi_build_hdr(f, fc, group ? BC : MAC, BSSID, rn(8) ? BSSID : MAC, sn);
    int amsdu = qos && rn(5) == 0;
    if (qos) { f[n++] = (u8)(tid | (amsdu ? 0x80 : 0)); f[n++] = 0; }
    if (qos && (fc & FC_ORDER)) { memset(f + n, 0, 4); n += 4; }
    int hl = n, bl = rn(5) ? rn(120) : rn(1600);
    if (amsdu && rn(3)) {                                                    /* a plausible A-MSDU with one bad subframe length */
        for (int k = 1 + rn(4); k > 0 && n + 64 < max; k--) {
            memcpy(f + n, rn(6) ? MAC : BC, 6); memcpy(f + n + 6, BSSID, 6);
            int sl = 8 + rn(40);
            f[n + 12] = 0; f[n + 13] = (u8)(rn(6) ? sl : rn(256));
            static const u8 llc[] = { 0xAA, 0xAA, 3, 0, 0, 0, 0x08, 0x00 };
            memcpy(f + n + 14, llc, 8); if (rn(8) == 0) { f[n + 20] = 0x88; f[n + 21] = 0x8E; }
            for (int i = 8; i < sl; i++) f[n + 14 + i] = (u8)rnd();
            n += 14 + sl; while ((n - hl) & 3) f[n++] = 0;
        }
    } else {
        static const u8 llc[] = { 0xAA, 0xAA, 3, 0, 0, 0 };
        if (rn(6)) { memcpy(f + n, llc, 6); n += 6; int t = rn(8); f[n++] = (u8)(t == 0 ? 0x88 : t == 1 ? 0x86 : 0x08); f[n++] = (u8)(t == 0 ? 0x8E : t == 1 ? 0xDD : t == 2 ? 0x06 : 0x00);
            if (t == 0 && rn(2)) { u8 rp[8] = { 0 }, non[32]; rp[7] = (u8)rnd(); for (int i = 0; i < 32; i++) non[i] = (u8)rnd(); n += make_key_frame(f + n, (u16)(rn(2) ? 0x008A : 0x13CA), rp, non, non, rn(2) ? 0 : 24); bl = 0; } }
        if (n + bl > max - 40) bl = max - 40 - n;
        for (int i = 0; i < bl; i++) f[n++] = (u8)rnd();
    }
    int enc = dev.keys_installed ? rn(12) != 0 : rn(12) == 0;
    if (enc) {
        f[1] |= 0x40;
        u64 pn = group ? gpn_next++ : pn_next++;
        if (rn(25) == 0) pn = (u64)rn(4);                                    /* a replay */
        n = ccmp_encrypt(group ? &gtk : &tk, f, n, hl, pn, group ? 1 + (rn(20) == 0) : 0);
        if (rn(25) == 0) f[hl + rn(n - hl)] ^= 1;                            /* broken MIC */
    }
    return n;
}

static void fuzz_station(int iters)
{
    static const u8 st[][3] = { { WIFI_DISCONNECTED, 0, 0 }, { WIFI_SCANNING, 0, 0 }, { WIFI_AUTHENTICATING, 0, 0 }, { WIFI_AUTHENTICATING, AKM_SAE, 1 },
        { WIFI_ASSOCIATING, AKM_PSK, 0 }, { WIFI_ASSOCIATING, 0, 0 }, { WIFI_HANDSHAKE, AKM_PSK, 0 }, { WIFI_HANDSHAKE, AKM_SAE, 1 },
        { WIFI_CONNECTED, 0, 0 }, { WIFI_CONNECTED, AKM_PSK, 0 }, { WIFI_CONNECTED, AKM_PSK_SHA256, 1 }, { WIFI_CONNECTED, AKM_SAE, 1 }, { WIFI_CONNECTED, AKM_PSK, 0 }, { WIFI_CONNECTED, AKM_SAE, 1 } };
    static u8 f[4200];
    wifi_rxinfo ri = { -50, 6, 0, 0, 0 };
    int si = 0, states_seen[7] = { 0 };
    for (int it = 0; it < iters; it++) {
        if (it % 64 == 0 || dev.state != st[si][0]) {
            if (it % 64 == 0) si = rn(14);
            /* the station may have left the state we put it in (a deauthentication, a failed handshake): a clean start */
            dev.reconnect_at = 0; dev.have_prof = 0;
            wifi_request_disconnect(&dev); wifi_run(&dev);
            put_state(st[si][0], st[si][1], st[si][2]);
            pn_next = gpn_next = ipn_next = 1 + (u64)it * 4;
        }
        states_seen[dev.state]++;
        int n = make_station_frame(f, 2300);
        if (rn(3) == 0) n = mutate(f, n, sizeof f);
        if (rn(200) == 0) { n = 2400 + rn(1700); for (int i = 24; i < n; i++) f[i] = (u8)rnd(); }   /* oversized */
        ri.decrypted = 0;
        EXACT(f, n, wifi_rx(&dev, p, n, &ri));
        host_now += (u64)rn(40);
        if (rn(4) == 0) wifi_run(&dev);
        if (dev.n_bss > WIFI_BSS_MAX) abort();
        for (int t = 0; t < 8; t++) if (dev.ba[t].stored > WIFI_BSS_MAX || (dev.ba[t].active && (dev.ba[t].win == 0 || dev.ba[t].win > WIFI_BA_WIN))) abort();
    }
    wifi_request_disconnect(&dev); wifi_run(&dev);
    for (int t = 0; t < 8; t++) if (dev.ba[t].stored || dev.ba[t].active) { printf("FAIL a block ack session survived the disconnect\n"); exit(1); }
    if (dev.sae) { kfree(dev.sae); dev.sae = NULL; }
    printf("ok   station: %d frames; states visited: disconnected %d, scanning %d, authenticating %d, associating %d, handshake %d, connected %d; %u frames sent in answer\n",
           iters, states_seen[0], states_seen[1], states_seen[3], states_seen[4], states_seen[5], states_seen[6], tx_count);
    printf("     counters: %u data frames delivered, %u undecryptable, %u replays, %u dropped, %u A-MSDUs, %u reordered, %u before-window, %u hole timeouts, %u block ack sessions\n",
           dev.rx_data, dev.rx_decrypt_fail, dev.rx_replay, dev.rx_dropped, dev.rx_amsdu, dev.rx_reordered, dev.rx_ba_dup, dev.rx_ba_timeout, dev.ba_sessions);
}

int main(int argc, char **argv)
{
    int iters = argc > 1 ? atoi(argv[1]) : 100000;
    rs = argc > 2 ? (u32)strtoul(argv[2], NULL, 0) | 1 : 0x2545F491;
    for (int i = 0; i < 16; i++) { TK[i] = (u8)(i + 1); GTK[i] = (u8)(0x40 + i); IGTK[i] = (u8)(0x80 + i); }
    for (int i = 0; i < 32; i++) PMK[i] = (u8)(0xA0 + i);
    aes_setkey(&tk, TK, 16); aes_setkey(&gtk, GTK, 16); aes_setkey(&igtk, IGTK, 16);
    net_init();
    memset(&dev, 0, sizeof dev);
    dev.ops = &ops; dev.name = "fuzz"; memcpy(dev.mac, MAC, 6);
    dev.caps.bands = 3; dev.caps.ht = 1; dev.caps.ht_cap = 0x2C; dev.caps.ht_mcs[0] = 0xFF;
    static const u8 ch[] = { 1, 6, 11, 36 };
    for (unsigned i = 0; i < sizeof ch; i++) { dev.caps.chans[i].chan = ch[i]; dev.caps.chans[i].band = ch[i] > 14; }
    dev.caps.n_chans = 4;
    wifi_attach(&dev);
    extern int wifi_ht_mode; wifi_ht_mode = 1;
    printf("fuzzing with seed 0x%x\n", rs);
    fuzz_parsers(iters);      printf("ok   parsers: %d mutated beacons / probe responses, RSN elements, A-MSDUs, MSDUs\n", iters);
    fuzz_supplicant(iters / 10); printf("ok   supplicant: %d handshakes with damaged EAPOL-Key frames (also correctly MIC'ed and wrapped ones)\n", iters / 10);
    fuzz_sae(iters / 200 + 20);  printf("ok   SAE: %d damaged commit / confirm messages; forbidden scalars, points off the curve and reflection are refused\n", iters / 200 + 20);
    fuzz_station(iters * 2);
    printf("fuzz: no crash, no sanitizer report\n");
    return 0;
}
