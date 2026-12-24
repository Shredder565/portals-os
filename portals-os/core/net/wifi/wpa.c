/*
 * wpa.c - the supplicant: WPA2-Personal (and the key handshakes of WPA3).
 *
 *   passphrase -> PMK        PBKDF2-HMAC-SHA1(passphrase, SSID, 4096, 256 bit)
 *   4-way handshake          EAPOL-Key messages 1..4 (IEEE 802.11 12.7.6)
 *   PTK                      PRF-384 (HMAC-SHA1) for AKM 2; KDF-SHA256 for
 *                            AKM 6 (PSK-SHA256, used with management frame
 *                            protection) and AKM 8 (SAE)
 *   MIC                      HMAC-SHA1-128 (key descriptor version 2) or
 *                            AES-128-CMAC (version 3, and 0 for SAE)
 *   GTK / IGTK               unwrapped from the key data (AES key wrap)
 *   group key handshake      messages 1..2 (12.7.7)
 *
 * This file only computes: it is handed a received EAPOL frame and writes
 * the reply; sta.c sends it and installs the keys it is told to install.
 * A retransmitted message 3 or group message 1 never re-installs a key that
 * is already in use (packet numbers are not reset: the "KRACK" attacks).
 * Not supported: TKIP / WPA1 (RC4 key data, Michael), WPA2-Enterprise (EAP).
 */
#include "ieee80211.h"

#define KI_VER      0x0007
#define KI_PAIRWISE 0x0008
#define KI_INSTALL  0x0040
#define KI_ACK      0x0080
#define KI_MIC      0x0100
#define KI_SECURE   0x0200
#define KI_ERROR    0x0400
#define KI_REQUEST  0x0800
#define KI_ENCRYPTED 0x1000

#define EK_INFO 5
#define EK_KEYLEN 7
#define EK_REPLAY 9
#define EK_NONCE 17
#define EK_IV 49
#define EK_RSC 65
#define EK_MIC 81
#define EK_DLEN 97
#define EK_DATA 99

static const char *last_err = "";
const char *wpa_last_error(void) { return last_err; }

void wpa_psk_to_pmk(const char *pass, const u8 *ssid, int ssid_len, u8 pmk[32])
{
    pbkdf2(hash_get(HASH_SHA1), pass, strlen(pass), ssid, (size_t)ssid_len, 4096, pmk, 32);
}

void wpa_prf_sha1(const u8 *key, int klen, const char *label, const u8 *data, int dlen, u8 *out, int olen)
{
    u8 d[20], c;
    hmac_ctx h;
    for (int i = 0, done = 0; done < olen; i++) {
        c = (u8)i;
        hmac_init(&h, hash_get(HASH_SHA1), key, (size_t)klen);
        hmac_update(&h, label, strlen(label) + 1);            /* the label and its terminating zero */
        hmac_update(&h, data, (size_t)dlen);
        hmac_update(&h, &c, 1);
        hmac_final(&h, d);
        int n = olen - done < 20 ? olen - done : 20;
        memcpy(out + done, d, (size_t)n);
        done += n;
    }
}

void wpa_kdf_sha256(const u8 *key, int klen, const char *label, const u8 *data, int dlen, u8 *out, int olen)
{
    u8 d[32], c[2], l[2];
    hmac_ctx h;
    wle16(l, (u16)(olen * 8));
    for (int i = 1, done = 0; done < olen; i++) {
        wle16(c, (u16)i);
        hmac_init(&h, hash_get(HASH_SHA256), key, (size_t)klen);
        hmac_update(&h, c, 2);
        hmac_update(&h, label, strlen(label));
        hmac_update(&h, data, (size_t)dlen);
        hmac_update(&h, l, 2);
        hmac_final(&h, d);
        int n = olen - done < 32 ? olen - done : 32;
        memcpy(out + done, d, (size_t)n);
        done += n;
    }
}

void wpa_derive_ptk(const u8 *pmk, int pmk_len, const u8 *aa, const u8 *spa, const u8 *an, const u8 *sn, int akm, wpa_ptk *ptk)
{
    u8 d[76], out[48];
    int a = memcmp(aa, spa, 6) < 0, n = memcmp(an, sn, 32) < 0;
    memcpy(d, a ? aa : spa, 6); memcpy(d + 6, a ? spa : aa, 6);
    memcpy(d + 12, n ? an : sn, 32); memcpy(d + 44, n ? sn : an, 32);
    if (akm == AKM_PSK_SHA256 || akm == AKM_SAE || akm == AKM_8021X_SHA256)
        wpa_kdf_sha256(pmk, pmk_len, "Pairwise key expansion", d, 76, out, 48);
    else
        wpa_prf_sha1(pmk, pmk_len, "Pairwise key expansion", d, 76, out, 48);
    memcpy(ptk->kck, out, 16); memcpy(ptk->kek, out + 16, 16); memcpy(ptk->tk, out + 32, 16);
    tls_wipe(out, sizeof out);
}

int wpa_eapol_mic(const u8 kck[16], int ver, const u8 *eapol, int len, u8 mic[16])
{
    if (ver == 2) {
        u8 d[20];
        hmac(hash_get(HASH_SHA1), kck, 16, eapol, (size_t)len, d);
        memcpy(mic, d, 16);
        return 0;
    }
    if (ver == 3 || ver == 0) {
        aes_key k;
        aes_setkey(&k, kck, 16);
        aes_cmac(&k, eapol, (size_t)len, mic);
        return 0;
    }
    return -1;                                                /* 1 = HMAC-MD5 (TKIP): not supported */
}

static int key_ver_for(int akm) { return akm == AKM_PSK || akm == AKM_8021X ? 2 : akm == AKM_PSK_SHA256 || akm == AKM_8021X_SHA256 ? 3 : 0; }

void wpa_sm_start(wpa_sm *s, const u8 *pmk, int pmk_len, const u8 *aa, const u8 *spa, int akm, int mfp,
                  const u8 *our_ie, int our_len, const u8 *ap_ie, int ap_len)
{
    memset(s, 0, sizeof *s);
    memcpy(s->pmk, pmk, (size_t)pmk_len); s->pmk_len = pmk_len;
    memcpy(s->aa, aa, 6); memcpy(s->spa, spa, 6);
    s->akm = akm; s->mfp = mfp;
    s->key_ver = key_ver_for(akm);
    if (our_len <= WIFI_IE_MAX) { memcpy(s->rsn_ie, our_ie, (size_t)our_len); s->rsn_ie_len = our_len; }
    if (ap_len && ap_len <= WIFI_IE_MAX) { memcpy(s->ap_rsn_ie, ap_ie, (size_t)ap_len); s->ap_rsn_ie_len = ap_len; }
    s->state = WPA_WAIT_M1;
}

/* an EAPOL-Key frame of ours; the MIC is computed with kck if not NULL */
static int build_key(wpa_sm *s, u8 *o, int max, u16 info, const u8 *replay, const u8 *nonce, const u8 *kd, int kdlen, const u8 *kck)
{
    int len = EK_DATA + kdlen;
    if (len > max) return 0;
    memset(o, 0, (size_t)len);
    o[0] = 2;                                                 /* 802.1X-2004 */
    o[1] = 3;                                                 /* EAPOL-Key */
    put16(o + 2, (u16)(len - 4));
    o[4] = 2;                                                 /* RSN key descriptor */
    put16(o + EK_INFO, (u16)(info | s->key_ver));
    memcpy(o + EK_REPLAY, replay, 8);
    if (nonce) memcpy(o + EK_NONCE, nonce, 32);
    put16(o + EK_DLEN, (u16)kdlen);
    if (kdlen) memcpy(o + EK_DATA, kd, (size_t)kdlen);
    if (kck) { u8 mic[16]; wpa_eapol_mic(kck, s->key_ver, o, len, mic); memcpy(o + EK_MIC, mic, 16); }
    return len;
}

/* The key data of message 3 / group message 1: elements and KDEs. */
static int parse_key_data(wpa_sm *s, const u8 *kd, int len, int pairwise, const u8 *rsc)
{
    int got_gtk = 0, rsn_seen = 0;
    for (int i = 0; i + 2 <= len; ) {
        u8 id = kd[i], l = kd[i + 1];
        if (id == 0xDD && l == 0) break;                      /* padding */
        if (i + 2 + l > len) { last_err = "key data: element runs past the end"; return -1; }
        const u8 *b = kd + i + 2;
        if (id == IE_RSN) {
            rsn_seen = 1;
            if (pairwise && s->ap_rsn_ie_len && (s->ap_rsn_ie_len != l + 2 || memcmp(s->ap_rsn_ie, kd + i, (size_t)l + 2))) {
                last_err = "message 3: the RSN element differs from the beacon's (downgrade attack?)";
                return -1;
            }
        } else if (id == 0xDD && l >= 4 && get32(b) == 0x000FAC01 && l >= 6 + 5 && l <= 6 + 32) {       /* GTK KDE */
            int idx = b[4] & 3, glen = l - 6;
            if (glen != 16) { last_err = "group cipher is not CCMP-128 (TKIP is not supported)"; return -1; }
            if (!(s->gtk_len == glen && s->gtk_idx == idx && !memcmp(s->gtk, b + 6, (size_t)glen))) {
                memcpy(s->gtk, b + 6, (size_t)glen);
                s->gtk_len = glen; s->gtk_idx = idx;
                memcpy(s->gtk_rsc, rsc, 8);
                s->install_gtk = 1;
            }
            got_gtk = 1;
        } else if (id == 0xDD && l == 4 + 2 + 6 + 16 && get32(b) == 0x000FAC09) {                         /* IGTK KDE */
            int idx = le16(b + 4);
            if (idx == 4 || idx == 5) {
                if (!(s->igtk_valid && s->igtk_idx == idx && !memcmp(s->igtk, b + 12, 16))) {
                    memcpy(s->igtk_ipn, b + 6, 6);
                    memcpy(s->igtk, b + 12, 16);
                    s->igtk_idx = idx; s->igtk_valid = 1;
                    s->install_igtk = 1;
                }
            }
        }
        i += 2 + l;
    }
    (void)rsn_seen;
    if (!got_gtk) { last_err = "no GTK in the key data"; return -1; }
    return 0;
}

int wpa_rx_eapol(wpa_sm *s, const u8 *e, int len, u8 *out, int max)
{
    last_err = "";
    if (len < 4 || e[1] != 3) { last_err = "not an EAPOL-Key frame"; return -1; }
    int blen = get16(e + 2);
    if (blen + 4 > len || blen + 4 < EK_DATA) { last_err = "EAPOL-Key frame too short"; return -1; }
    len = blen + 4;                                           /* ignore trailing padding */
    if (e[4] != 2) { last_err = "not an RSN key descriptor (WPA1/TKIP is not supported)"; return -1; }
    u16 info = get16(e + EK_INFO);
    int kdlen = get16(e + EK_DLEN);
    if (EK_DATA + kdlen > len) { last_err = "key data length runs past the frame"; return -1; }
    if ((info & KI_VER) != s->key_ver) { last_err = "unexpected key descriptor version"; return -1; }
    if (!(info & KI_ACK) || (info & KI_REQUEST)) { last_err = "not from an authenticator"; return -1; }
    if (s->state == WPA_IDLE || s->state == WPA_FAILED) { last_err = "no handshake in progress"; return -1; }
    const u8 *replay = e + EK_REPLAY;
    if (s->replay_valid && memcmp(replay, s->replay, 8) <= 0) { last_err = "replay counter not increased"; return -1; }

    if ((info & KI_PAIRWISE) && !(info & KI_MIC)) {
        /* ---- message 1: ANonce ---- */
        if (info & (KI_SECURE | KI_INSTALL | KI_ENCRYPTED)) { last_err = "message 1 with wrong flags"; return -1; }
        memcpy(s->anonce, e + EK_NONCE, 32);
        /* one SNonce per association: a repeated message 1 with the same ANonce gives the same PTK */
        if (!s->m1_count) wifi_random(s->snonce, 32);
        s->m1_count++;
        wpa_derive_ptk(s->pmk, s->pmk_len, s->aa, s->spa, s->anonce, s->snonce, s->akm, &s->tptk);
        s->tptk_valid = 1;
        u8 kd[WIFI_IE_MAX + 8];
        int kn = s->rsn_ie_len;
        memcpy(kd, s->rsn_ie, (size_t)kn);
        if (s->rsnxe_len) { memcpy(kd + kn, s->rsnxe, (size_t)s->rsnxe_len); kn += s->rsnxe_len; }
        if (s->state == WPA_WAIT_M1) s->state = WPA_WAIT_M3;
        return build_key(s, out, max, KI_PAIRWISE | KI_MIC, replay, s->snonce, kd, kn, s->tptk.kck);
    }

    /* everything else carries a MIC */
    const wpa_ptk *k = (info & KI_PAIRWISE) && s->tptk_valid ? &s->tptk : s->ptk_valid ? &s->ptk : NULL;
    if (!k) { last_err = "no key to check the MIC with"; return -1; }
    u8 tmp[512], mic[16];
    if (len > (int)sizeof tmp) { last_err = "EAPOL-Key frame too long"; return -1; }
    memcpy(tmp, e, (size_t)len);
    memset(tmp + EK_MIC, 0, 16);
    wpa_eapol_mic(k->kck, s->key_ver, tmp, len, mic);
    if (!ct_memeq(mic, e + EK_MIC, 16)) { s->mic_failures++; last_err = "bad MIC"; return -1; }
    if (!(info & KI_ENCRYPTED) || kdlen < 24 || kdlen % 8) { last_err = "key data not encrypted"; return -1; }
    u8 kd[400];
    aes_key kek;
    aes_setkey(&kek, k->kek, 16);
    if (kdlen > (int)sizeof kd + 8 || aes_unwrap(&kek, e + EK_DATA, kdlen, kd) < 0) { last_err = "key data: unwrap failed"; return -1; }
    kdlen -= 8;

    if (info & KI_PAIRWISE) {
        /* ---- message 3 ---- */
        if (memcmp(e + EK_NONCE, s->anonce, 32)) { last_err = "message 3: ANonce changed"; return -1; }
        if (!(info & KI_INSTALL)) { last_err = "message 3 without Install"; return -1; }
        if (parse_key_data(s, kd, kdlen, 1, e + EK_RSC) < 0) { s->state = WPA_FAILED; return -1; }
        memcpy(s->replay, replay, 8); s->replay_valid = 1;
        s->m3_count++;
        if (!s->ptk_valid || memcmp(s->ptk.tk, s->tptk.tk, 16)) {            /* never reinstall the key in use */
            s->ptk = s->tptk; s->ptk_valid = 1;
            s->install_ptk = 1;
        }
        s->state = WPA_DONE;
        tls_wipe(kd, sizeof kd);
        return build_key(s, out, max, KI_PAIRWISE | KI_MIC | KI_SECURE, replay, NULL, NULL, 0, s->ptk.kck);
    }
    /* ---- group key handshake, message 1 ---- */
    if (s->state != WPA_DONE) { last_err = "group key message before the 4-way handshake finished"; return -1; }
    if (parse_key_data(s, kd, kdlen, 0, e + EK_RSC) < 0) return -1;
    memcpy(s->replay, replay, 8); s->replay_valid = 1;
    s->group_rekeys++;
    tls_wipe(kd, sizeof kd);
    return build_key(s, out, max, KI_MIC | KI_SECURE, replay, NULL, NULL, 0, s->ptk.kck);
}
