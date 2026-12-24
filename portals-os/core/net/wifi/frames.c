/*
 * frames.c - 802.11 frames: information elements, beacons / probe responses
 * into a wifi_bss, building the management frames a station sends, and the
 * conversion between 802.11 data frames and Ethernet frames (LLC/SNAP, QoS
 * data, A-MSDU on receive).
 */
#include "ieee80211.h"

const char *wifi_sec_names[] = { "open", "WEP", "WPA", "WPA2-Personal", "WPA3-Personal", "Enterprise (802.1X)", "OWE", "unknown" };
int wifi_ht_mode = 1;              /* 0: associate as 802.11a/b/g only; 1: HT (802.11n), 20 MHz */

/* ---- information elements ---------------------------------------------------- */
const u8 *wifi_ie_find(const u8 *ies, int len, u8 id)
{
    for (int i = 0; i + 2 <= len; i += 2 + ies[i + 1]) {
        if (i + 2 + ies[i + 1] > len) return NULL;
        if (ies[i] == id) return ies + i;
    }
    return NULL;
}

const u8 *wifi_ie_find_vendor(const u8 *ies, int len, u32 oui_type)
{
    for (int i = 0; i + 2 <= len; i += 2 + ies[i + 1]) {
        if (i + 2 + ies[i + 1] > len) return NULL;
        if (ies[i] == IE_VENDOR && ies[i + 1] >= 4 && get32(ies + i + 2) == oui_type) return ies + i;
    }
    return NULL;
}

const u8 *wifi_ie_find_ext(const u8 *ies, int len, u8 ext_id)
{
    for (int i = 0; i + 2 <= len; i += 2 + ies[i + 1]) {
        if (i + 2 + ies[i + 1] > len) return NULL;
        if (ies[i] == IE_EXT && ies[i + 1] >= 1 && ies[i + 2] == ext_id) return ies + i;
    }
    return NULL;
}

/* RSN element body (after id, len), or the WPA vendor element body after the
 * 4-byte OUI+type (wpa1). Every field after the version is optional. */
int wifi_parse_rsn(const u8 *b, int len, int wpa1, u32 *pairwise, u8 *group, u32 *akms, u16 *caps, u8 *group_mgmt)
{
    u32 oui = wpa1 ? 0x0050F200u : 0x000FAC00u;
    int i = 0;
    *pairwise = 0; *akms = 0; *group = 0; *caps = 0; *group_mgmt = 0;
    if (len < 2 || le16(b) != 1) return -1;
    i = 2;
    if (i + 4 > len) { *group = CIPHER_CCMP; *pairwise = 1u << CIPHER_CCMP; *akms = 1u << AKM_8021X; return 0; }   /* defaults */
    if ((get32(b + i) & 0xFFFFFF00u) == oui) *group = b[i + 3];
    i += 4;
    if (i + 2 > len) return 0;
    int n = le16(b + i); i += 2;
    if (i + 4 * n > len) return -1;
    for (int k = 0; k < n; k++, i += 4)
        if ((get32(b + i) & 0xFFFFFF00u) == oui && b[i + 3] < 32) *pairwise |= 1u << b[i + 3];
    if (i + 2 > len) return 0;
    n = le16(b + i); i += 2;
    if (i + 4 * n > len) return -1;
    for (int k = 0; k < n; k++, i += 4)
        if ((get32(b + i) & 0xFFFFFF00u) == oui && b[i + 3] < 32) *akms |= 1u << b[i + 3];
    if (i + 2 > len) return 0;
    *caps = le16(b + i); i += 2;
    if (wpa1 || i + 2 > len) return 0;
    n = le16(b + i); i += 2 + 16 * n;                    /* PMKIDs */
    if (i + 4 > len) { if (*caps & 0x0080) *group_mgmt = CIPHER_BIP; return 0; }
    if ((get32(b + i) & 0xFFFFFF00u) == oui) *group_mgmt = b[i + 3];
    return 0;
}

int wifi_chan_to_freq(int chan, int band)
{
    if (band == 2) return chan == 2 ? 5935 : 5950 + 5 * chan;
    if (band == 0 || chan <= 14) return chan == 14 ? 2484 : 2407 + 5 * chan;
    return 5000 + 5 * chan;
}

int wifi_freq_to_chan(int freq, int *band)
{
    int b = 0, c;
    if (freq == 2484) c = 14;
    else if (freq < 2500) c = (freq - 2407) / 5;
    else if (freq >= 5950) { b = 2; c = (freq - 5950) / 5; }
    else { b = 1; c = (freq - 5000) / 5; }
    if (band) *band = b;
    return c;
}

static int popcount8(u8 v) { int n = 0; for (; v; v &= (u8)(v - 1)) n++; return n; }

int wifi_parse_beacon(const u8 *f, int len, wifi_bss *b, int chan_hint, int band_hint, int rssi, u64 now)
{
    if (len < 24 + 12) return -1;
    u16 fc = le16(f);
    if (FC_KIND(fc) != FC_BEACON && FC_KIND(fc) != FC_PROBE_RESP) return -1;
    memset(b, 0, sizeof *b);
    memcpy(b->bssid, f + 16, 6);
    b->tsf = (u64)le32(f + 24) | (u64)le32(f + 28) << 32;
    b->beacon_int = le16(f + 32);
    b->capab = le16(f + 34);
    b->rssi = (s8)rssi;
    b->last_seen = now;
    b->from_probe = FC_KIND(fc) == FC_PROBE_RESP;
    const u8 *ies = f + 36;
    int n = len - 36;
    /* every element must fit: a truncated frame is not trusted at all */
    for (int i = 0; i < n; ) { if (i + 2 > n || i + 2 + ies[i + 1] > n) return -1; i += 2 + ies[i + 1]; }

    const u8 *e;
    if ((e = wifi_ie_find(ies, n, IE_SSID)) && e[1] <= WIFI_SSID_MAX) {
        b->ssid_len = e[1];
        memcpy(b->ssid, e + 2, e[1]);
        int hidden = 1;
        for (int i = 0; i < e[1]; i++) if (e[2 + i]) hidden = 0;
        if (hidden) b->ssid_len = 0;                      /* hidden: empty or all zeros */
    }
    for (int pass = 0; pass < 2; pass++)
        if ((e = wifi_ie_find(ies, n, pass ? IE_XRATES : IE_RATES)))
            for (int i = 0; i < e[1] && b->nrates < 16; i++) {
                if ((e[2 + i] & 0x7F) == 123) { b->sae_h2e_only = 1; continue; }   /* BSS membership selector: SAE H2E only */
                if ((e[2 + i] & 0x7F) >= 0x7C) continue;                             /* other selectors (HT/VHT PHY...) */
                b->rates[b->nrates++] = e[2 + i];
            }
    b->channel = (u8)chan_hint;
    b->band = (u8)band_hint;
    if ((e = wifi_ie_find(ies, n, IE_DS)) && e[1] >= 1) b->channel = e[2];
    if ((e = wifi_ie_find(ies, n, IE_TIM)) && e[1] >= 2) b->dtim_period = e[3];
    if ((e = wifi_ie_find(ies, n, IE_COUNTRY)) && e[1] >= 3) memcpy(b->country, e + 2, 2);
    if ((e = wifi_ie_find(ies, n, IE_ERP)) && e[1] >= 1) b->erp = e[2];
    if ((e = wifi_ie_find(ies, n, IE_HT_CAP)) && e[1] >= 26) {
        b->ht = 1;
        b->ht_cap = le16(e + 2);
        b->ht_ampdu = e[4];
        memcpy(b->ht_mcs, e + 5, 4);
        b->nss = 0;
        for (int i = 0; i < 4; i++) if (b->ht_mcs[i]) b->nss = (u8)(i + 1);
    }
    if ((e = wifi_ie_find(ies, n, IE_HT_OP)) && e[1] >= 22) {
        if (!wifi_ie_find(ies, n, IE_DS)) b->channel = e[2];
        b->ht_width40 = (e[3] & 3) && (e[3] & 4);
    }
    if ((e = wifi_ie_find(ies, n, IE_VHT_CAP)) && e[1] >= 12) {
        b->vht = 1;
        b->vht_cap = le32(e + 2);
        b->vht_mcs_rx = le16(e + 6);
        int ss = 0;
        for (int i = 0; i < 8; i++) if (((b->vht_mcs_rx >> (2 * i)) & 3) != 3) ss = i + 1;
        if (ss > b->nss) b->nss = (u8)ss;
    }
    if ((e = wifi_ie_find(ies, n, IE_VHT_OP)) && e[1] >= 5) b->vht_width = e[2];
    if ((e = wifi_ie_find_ext(ies, n, IE_EXT_HE_CAP)) && e[1] >= 1 + 6 + 11) {
        b->he = 1;
        memcpy(b->he_mac, e + 3, 6);
        memcpy(b->he_phy, e + 9, 11);
    }
    if (!b->nss) b->nss = 1;
    (void)popcount8;
    if (!b->band && b->channel > 14) b->band = 1;
    b->freq = (u16)wifi_chan_to_freq(b->channel, b->band);
    if (wifi_ie_find_vendor(ies, n, 0x0050F202)) b->wmm = 1;
    if ((e = wifi_ie_find(ies, n, IE_RSNX)) && e[1] >= 1 && e[1] + 2 <= (int)sizeof b->rsnxe) {
        memcpy(b->rsnxe, e, (size_t)e[1] + 2);
        b->rsnxe_len = (u8)(e[1] + 2);
        b->sae_h2e = (e[2] >> 5) & 1;
    }

    /* security */
    u16 caps = 0;
    int have_rsn = 0;
    if ((e = wifi_ie_find(ies, n, IE_RSN))) {
        if (wifi_parse_rsn(e + 2, e[1], 0, &b->pairwise, &b->group, &b->akms, &caps, &b->group_mgmt) == 0) {
            have_rsn = 1;
            b->mfpc = (caps >> 7) & 1;
            b->mfpr = (caps >> 6) & 1;
            if (e[1] + 2 <= WIFI_IE_MAX) { memcpy(b->rsn_ie, e, (size_t)e[1] + 2); b->rsn_ie_len = (u8)(e[1] + 2); }
        }
    }
    if ((e = wifi_ie_find_vendor(ies, n, 0x0050F201))) {
        u32 akm1; u16 c1; u8 gm;
        if (wifi_parse_rsn(e + 6, e[1] - 4, 1, &b->wpa1_pairwise, &b->wpa1_group, &akm1, &c1, &gm) == 0) b->wpa1 = 1;
    }
    if (have_rsn) {
        u32 psk = b->akms & (1u << AKM_PSK | 1u << AKM_PSK_SHA256 | 1u << AKM_FT_PSK);
        u32 sae = b->akms & (1u << AKM_SAE | 1u << AKM_FT_SAE);
        u32 eap = b->akms & (1u << AKM_8021X | 1u << AKM_8021X_SHA256);
        if (psk) b->sec = WIFI_SEC_WPA2_PSK;              /* WPA2, or WPA2/WPA3 transition (akms has SAE too) */
        else if (sae) b->sec = WIFI_SEC_WPA3_SAE;
        else if (eap) b->sec = WIFI_SEC_ENTERPRISE;
        else if (b->akms & (1u << AKM_OWE)) b->sec = WIFI_SEC_OWE;
        else b->sec = WIFI_SEC_UNKNOWN;
    } else if (b->wpa1) b->sec = WIFI_SEC_WPA;
    else if (b->capab & CAP_PRIVACY) b->sec = WIFI_SEC_WEP;
    else b->sec = WIFI_SEC_OPEN;
    return 0;
}

/* ---- building frames --------------------------------------------------------------- */
int wifi_build_hdr(u8 *f, u16 fc, const u8 *a1, const u8 *a2, const u8 *a3, u16 seq)
{
    wle16(f, fc);
    wle16(f + 2, 0);                                      /* duration: the device fills it in */
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, a2, 6);
    memcpy(f + 16, a3, 6);
    wle16(f + 22, (u16)(seq << 4));
    return 24;
}

static const u8 bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const u8 rates_24[] = { 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24 };     /* 1 2 5.5 11 (basic) 6 9 12 18 */
static const u8 xrates_24[] = { 0x30, 0x48, 0x60, 0x6C };                              /* 24 36 48 54 */
static const u8 rates_5[] = { 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };      /* 6 9 12 18 24 36 48 54 */

static int put_rates(u8 *p, int band)
{
    int n = 0;
    if (band == 0) {
        p[n++] = IE_RATES; p[n++] = sizeof rates_24; memcpy(p + n, rates_24, sizeof rates_24); n += sizeof rates_24;
        p[n++] = IE_XRATES; p[n++] = sizeof xrates_24; memcpy(p + n, xrates_24, sizeof xrates_24); n += sizeof xrates_24;
    } else {
        p[n++] = IE_RATES; p[n++] = sizeof rates_5; memcpy(p + n, rates_5, sizeof rates_5); n += sizeof rates_5;
    }
    return n;
}

int wifi_build_probe_req(u8 *f, const u8 *sa, const u8 *ssid, int ssid_len, int band, u16 seq, const u8 *ht_cap26)
{
    int n = wifi_build_hdr(f, FC_PROBE_REQ, bcast, sa, bcast, seq);
    f[n++] = IE_SSID; f[n++] = (u8)ssid_len;
    if (ssid_len) { memcpy(f + n, ssid, (size_t)ssid_len); n += ssid_len; }
    n += put_rates(f + n, band);
    if (ht_cap26) { f[n++] = IE_HT_CAP; f[n++] = 26; memcpy(f + n, ht_cap26, 26); n += 26; }
    return n;
}

int wifi_build_auth(u8 *f, const u8 *bssid, const u8 *sa, u16 alg, u16 trans, u16 status, const u8 *body, int body_len, u16 seq)
{
    int n = wifi_build_hdr(f, FC_AUTH, bssid, sa, bssid, seq);
    wle16(f + n, alg); wle16(f + n + 2, trans); wle16(f + n + 4, status);
    n += 6;
    if (body_len) { memcpy(f + n, body, (size_t)body_len); n += body_len; }
    return n;
}

int wifi_build_deauth(u8 *f, u16 fc, const u8 *bssid, const u8 *sa, u16 reason, u16 seq)
{
    int n = wifi_build_hdr(f, fc, bssid, sa, bssid, seq);
    wle16(f + n, reason);
    return n + 2;
}

/* Our RSN element for this BSS: CCMP pairwise, the AP's group cipher, one AKM. */
int wifi_build_rsn_ie(u8 *o, const wifi_bss *bss, int akm, int mfp, const u8 *pmkid)
{
    int n = 0;
    o[n++] = IE_RSN; o[n++] = 0;
    wle16(o + n, 1); n += 2;
    put32(o + n, 0x000FAC00u | (bss->group ? bss->group : CIPHER_CCMP)); n += 4;
    wle16(o + n, 1); n += 2; put32(o + n, 0x000FAC00u | CIPHER_CCMP); n += 4;
    wle16(o + n, 1); n += 2; put32(o + n, 0x000FAC00u | (u32)akm); n += 4;
    u16 caps = 0;
    if (mfp) caps |= 0x0080;                              /* MFPC */
    if (mfp && bss->mfpr) caps |= 0x0040;                 /* MFPR when the AP insists */
    wle16(o + n, caps); n += 2;
    if (pmkid || mfp) {
        wle16(o + n, pmkid ? 1 : 0); n += 2;
        if (pmkid) { memcpy(o + n, pmkid, 16); n += 16; }
    }
    if (mfp) { put32(o + n, 0x000FAC00u | (bss->group_mgmt ? bss->group_mgmt : CIPHER_BIP)); n += 4; }
    o[1] = (u8)(n - 2);
    return n;
}

int wifi_build_assoc_req(u8 *f, wifi_dev *dev, const wifi_bss *bss, const u8 *rsn_ie, int rsn_len,
                         const u8 *prev_ap, int with_rsnxe, u16 seq)
{
    int n = wifi_build_hdr(f, prev_ap ? FC_REASSOC_REQ : FC_ASSOC_REQ, bss->bssid, dev->mac, bss->bssid, seq);
    u16 cap = CAP_ESS;
    if (bss->sec != WIFI_SEC_OPEN) cap |= CAP_PRIVACY;
    if (bss->band == 0) cap |= (bss->capab & (CAP_SHORT_PREAMBLE | CAP_SHORT_SLOT));
    wle16(f + n, cap); n += 2;
    wle16(f + n, 10); n += 2;                             /* listen interval, in beacons */
    if (prev_ap) { memcpy(f + n, prev_ap, 6); n += 6; }
    f[n++] = IE_SSID; f[n++] = bss->ssid_len; memcpy(f + n, bss->ssid, bss->ssid_len); n += bss->ssid_len;
    n += put_rates(f + n, bss->band);
    if (rsn_len) { memcpy(f + n, rsn_ie, (size_t)rsn_len); n += rsn_len; }
    int ccmp_only = bss->sec == WIFI_SEC_OPEN || (bss->pairwise & (1u << CIPHER_CCMP));
    if (wifi_ht_mode && dev->caps.ht && bss->ht && ccmp_only) {
        f[n++] = IE_HT_CAP; f[n++] = 26;
        memset(f + n, 0, 26);
        wle16(f + n, dev->caps.ht_cap);
        f[n + 2] = dev->caps.ht_ampdu;
        memcpy(f + n + 3, dev->caps.ht_mcs, 16);
        n += 26;
    }
    if (with_rsnxe) { f[n++] = IE_RSNX; f[n++] = 1; f[n++] = 0x20; }       /* SAE hash-to-element */
    if (bss->wmm) {
        static const u8 wmm[] = { IE_VENDOR, 7, 0x00, 0x50, 0xF2, 0x02, 0x00, 0x01, 0x00 };   /* WMM information element, no U-APSD */
        memcpy(f + n, wmm, sizeof wmm); n += sizeof wmm;
    }
    return n;
}

/* ---- data frames ----------------------------------------------------------------------- */
int wifi_hdrlen(const u8 *f, int len)
{
    if (len < 10) return -1;
    u16 fc = le16(f);
    int n;
    if ((fc & FC_TYPE_MASK) == FC_TYPE_DATA) {
        n = 24;
        if ((fc & (FC_TODS | FC_FROMDS)) == (FC_TODS | FC_FROMDS)) n += 6;
        if (fc & 0x0080) { n += 2; if (fc & FC_ORDER) n += 4; }
    } else if ((fc & FC_TYPE_MASK) == FC_TYPE_MGMT) {
        n = 24;
        if (fc & FC_ORDER) n += 4;
    } else return -1;
    return n <= len ? n : -1;
}

static const u8 rfc1042[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
static const u8 bridge_tunnel[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0xF8 };

int wifi_eth_to_80211(u8 *o, const u8 *eth, int len, const u8 *bssid, int qos, int tid, u16 seq, int protect, int *hdrlen)
{
    if (len < 14) return -1;
    u16 type = get16(eth + 12);
    int n = wifi_build_hdr(o, (u16)((qos ? FC_QOS_DATA : FC_DATA) | FC_TODS | (protect ? FC_PROTECTED : 0)), bssid, eth + 6, eth, seq);
    if (qos) { o[n++] = (u8)(tid & 15); o[n++] = 0; }
    *hdrlen = n;
    if (type >= 0x0600) {
        memcpy(o + n, (type == 0x80F3 || type == 0x8137) ? bridge_tunnel : rfc1042, 6); n += 6;
        memcpy(o + n, eth + 12, (size_t)len - 12); n += len - 12;
    } else {                                              /* 802.3 length: the LLC header is already there */
        memcpy(o + n, eth + 14, (size_t)len - 14); n += len - 14;
    }
    return n;
}

int wifi_msdu_to_eth(u8 *o, int max, const u8 *da, const u8 *sa, const u8 *m, int len)
{
    if (len < 0) return -1;
    memcpy(o, da, 6);
    memcpy(o + 6, sa, 6);
    if (len >= 8) {
        u16 type = get16(m + 6);
        if ((!memcmp(m, rfc1042, 6) && type != 0x80F3 && type != 0x8137) || !memcmp(m, bridge_tunnel, 6)) {
            if (12 + len - 6 > max) return -1;
            memcpy(o + 12, m + 6, (size_t)len - 6);
            return 12 + len - 6;
        }
    }
    if (14 + len > max) return -1;
    put16(o + 12, (u16)len);
    memcpy(o + 14, m, (size_t)len);
    return 14 + len;
}

int wifi_amsdu_split(const u8 *b, int len, const u8 *own, const u8 *bssid, wifi_eth_fn fn, void *ctx)
{
    int count = 0;
    static u8 eth[2400];
    (void)bssid;
    /* An A-MSDU whose first subframe "destination" is the LLC/SNAP header is a
     * plain MSDU made to look like an A-MSDU (frame aggregation attacks): drop. */
    if (len >= 6 && !memcmp(b, rfc1042, 6)) return -1;
    for (int i = 0; i + 14 <= len; ) {
        const u8 *da = b + i, *sa = b + i + 6;
        int mlen = get16(b + i + 12);
        if (i + 14 + mlen > len) return count ? count : -1;
        /* only what could have been sent to us directly */
        if (!memcmp(da, own, 6) || (da[0] & 1)) {
            int n = wifi_msdu_to_eth(eth, sizeof eth, da, sa, b + i + 14, mlen);
            if (n > 0) { fn(ctx, eth, n); count++; }
        }
        i += (14 + mlen + 3) & ~3;
    }
    return count;
}
