/*
 * wifisim.c - a virtual Wi-Fi adapter with its own little world, for
 * machines without Wi-Fi hardware (every virtual machine): the shell command
 * "wifi sim" creates it. Around it are three access points, simulated in
 * this file:
 *     "Portals-Open"    open
 *     "Portals-WPA2"    WPA2-Personal, passphrase "portals123"
 *     "Portals-WPA3"    WPA3-Personal (SAE), password "portals123"
 * each with a DHCP server (10.77.x.0/24) and a gateway that answers ARP and
 * ping. Everything above the driver is the real thing: the 802.11 stack,
 * the supplicant, CCMP, the registry profiles, wlanapi.dll, the tray status
 * - so the Wi-Fi user interface can be developed and tested in QEMU.
 * The access points use the same cryptographic code as the station (the
 * independent check of that code is tests/net/wifi, on the build machine).
 */
#include "../../../net/wifi/ieee80211.h"
#include "wifi_kernel.h"

#define NAP 3
typedef struct {
    const char *ssid; u8 bssid[6]; u8 chan; s8 rssi; int sec;            /* 0 open, 1 WPA2, 2 WPA3 */
    u8 pmk[32], anonce[32], gtk[16]; wpa_ptk ptk; aes_key tk;
    int authed, assoc, hs, keys; u64 replay, tx_pn, rx_pn; u16 seq;
    sae_ctx sae; u8 sta_rsn[40]; int sta_rsn_len, akm;
} sim_ap;
static sim_ap aps[NAP] = {
    { .ssid = "Portals-Open", .bssid = { 2, 0x50, 0x53, 0x49, 0x4D, 1 }, .chan = 1, .rssi = -48, .sec = 0 },
    { .ssid = "Portals-WPA2", .bssid = { 2, 0x50, 0x53, 0x49, 0x4D, 2 }, .chan = 6, .rssi = -57, .sec = 1 },
    { .ssid = "Portals-WPA3", .bssid = { 2, 0x50, 0x53, 0x49, 0x4D, 3 }, .chan = 36, .rssi = -66, .sec = 2 },
};
static const char sim_pass[] = "portals123";
static wifi_dev dev;
static sim_ap *cur;
static struct { u16 len; u8 chan; s8 rssi; u8 d[1600]; } q[32];
static int qh, qt, scan_pending;
static u64 next_beacon, scan_until;

static void to_sta(sim_ap *a, const u8 *f, int len)
{
    int n = (qh + 1) % 32;
    if (n == qt || len > 1600) return;
    memcpy(q[qh].d, f, (size_t)len); q[qh].len = (u16)len; q[qh].chan = a->chan; q[qh].rssi = a->rssi;
    qh = n;
    wifi_kernel_wake();
}

static int ap_hdr(sim_ap *a, u8 *f, u16 fc, const u8 *da, const u8 *a3)
{
    a->seq = (u16)((a->seq + 1) & 0xFFF);
    return wifi_build_hdr(f, fc, da, a->bssid, a3 ? a3 : a->bssid, a->seq);
}

static int ap_rsn(sim_ap *a, u8 *o)
{
    static const u8 wpa2[] = { 48, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0 };
    static const u8 wpa3[] = { 48, 26, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 8, 0xC0, 0, 0, 0, 0, 0x0F, 0xAC, 6 };
    if (a->sec == 1) { memcpy(o, wpa2, sizeof wpa2); return sizeof wpa2; }
    if (a->sec == 2) { memcpy(o, wpa3, sizeof wpa3); return sizeof wpa3; }
    return 0;
}

static int ap_ies(sim_ap *a, u8 *o)
{
    static const u8 wmm[] = { 0xDD, 24, 0x00, 0x50, 0xF2, 0x02, 0x01, 0x01, 0x80, 0x00, 0x03, 0xA4, 0, 0, 0x27, 0xA4, 0, 0, 0x42, 0x43, 0x5E, 0, 0x62, 0x32, 0x2F, 0 };
    int n = 0, sl = (int)strlen(a->ssid);
    o[n++] = IE_SSID; o[n++] = (u8)sl; memcpy(o + n, a->ssid, (size_t)sl); n += sl;
    o[n++] = IE_RATES; o[n++] = 8;
    memcpy(o + n, a->chan > 14 ? "\x8C\x12\x98\x24\xB0\x48\x60\x6C" : "\x82\x84\x8B\x96\x0C\x12\x18\x24", 8); n += 8;
    o[n++] = IE_DS; o[n++] = 1; o[n++] = a->chan;
    o[n++] = IE_TIM; o[n++] = 4; o[n++] = 0; o[n++] = 1; o[n++] = 0; o[n++] = 0;
    n += ap_rsn(a, o + n);
    o[n++] = IE_HT_CAP; o[n++] = 26; memset(o + n, 0, 26); o[n] = 0x2C; o[n + 2] = 0x17; o[n + 3] = 0xFF; n += 26;
    o[n++] = IE_HT_OP; o[n++] = 22; memset(o + n, 0, 22); o[n] = a->chan; n += 22;
    memcpy(o + n, wmm, sizeof wmm); n += sizeof wmm;
    return n;
}

static void ap_beacon(sim_ap *a, const u8 *probe_to)
{
    static const u8 bc[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    u8 f[400];
    int n = ap_hdr(a, f, probe_to ? FC_PROBE_RESP : FC_BEACON, probe_to ? probe_to : bc, NULL);
    u64 tsf = tick_ms() * 1000;
    for (int i = 0; i < 8; i++) f[n++] = (u8)(tsf >> (8 * i));
    wle16(f + n, 100); n += 2;
    wle16(f + n, (u16)(CAP_ESS | CAP_SHORT_SLOT | (a->sec ? CAP_PRIVACY : 0))); n += 2;
    n += ap_ies(a, f + n);
    to_sta(a, f, n);
}

/* an Ethernet payload from the "LAN" to the station (encrypted when keys are on) */
static void ap_send_eth(sim_ap *a, const u8 *da, u16 type, const u8 *p, int len, int force_plain)
{
    u8 f[1700];
    int n = ap_hdr(a, f, FC_QOS_DATA | FC_FROMDS, da, a->bssid);
    f[n++] = 0; f[n++] = 0;
    memcpy(f + n, "\xAA\xAA\x03\x00\x00\x00", 6); n += 6;
    put16(f + n, type); n += 2;
    memcpy(f + n, p, (size_t)len); n += len;
    if (a->keys && !force_plain) n = ccmp_encrypt(&a->tk, f, n, 26, ++a->tx_pn, 0);
    to_sta(a, f, n);
}

/* ---- the authenticator's side of the 4-way handshake ---------------------------------------- */
static int key_ver(sim_ap *a) { return a->akm == AKM_PSK ? 2 : 0; }
static void ap_key_frame(sim_ap *a, u16 info, const u8 *kd, int kdlen, int mic, int plain)
{
    u8 e[300];
    int len = 99 + kdlen;
    memset(e, 0, sizeof e);
    e[0] = 2; e[1] = 3; put16(e + 2, (u16)(len - 4)); e[4] = 2;
    put16(e + 5, (u16)(info | key_ver(a))); put16(e + 7, 16);
    a->replay++;
    for (int i = 0; i < 8; i++) e[9 + i] = (u8)(a->replay >> (8 * (7 - i)));
    memcpy(e + 17, a->anonce, 32);
    put16(e + 97, (u16)kdlen);
    if (kdlen) memcpy(e + 99, kd, (size_t)kdlen);
    if (mic) { u8 m[16]; wpa_eapol_mic(a->ptk.kck, key_ver(a), e, len, m); memcpy(e + 81, m, 16); }
    ap_send_eth(a, dev.mac, 0x888E, e, len, plain);
}
static void ap_m1(sim_ap *a) { wifi_random(a->anonce, 32); a->hs = 1; ap_key_frame(a, 0x0008 | 0x0080, NULL, 0, 0, 1); }

static void ap_eapol(sim_ap *a, const u8 *e, int len)
{
    u8 tmp[300], mic[16];
    if (len < 99 || len > 300 || e[1] != 3) return;
    u16 info = get16(e + 5);
    memcpy(tmp, e, (size_t)len); memset(tmp + 81, 0, 16);
    if (a->hs == 1 && (info & 0x0100) && !(info & 0x0200)) {              /* message 2 */
        wpa_derive_ptk(a->pmk, 32, a->bssid, dev.mac, a->anonce, e + 17, a->akm, &a->ptk);
        wpa_eapol_mic(a->ptk.kck, key_ver(a), tmp, len, mic);
        if (memcmp(mic, e + 81, 16)) {                                    /* wrong passphrase: throw the station out */
            u8 f[32];
            int n = ap_hdr(a, f, FC_DEAUTH, dev.mac, NULL);
            wle16(f + n, 15);
            to_sta(a, f, n + 2);
            a->assoc = a->authed = 0; a->hs = 0;
            return;
        }
        /* message 3: our RSN element + the GTK, wrapped with the KEK */
        u8 kd[80], w[96];
        aes_key kek;
        int n = ap_rsn(a, kd);
        static const u8 kde[] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 1, 1, 0 };
        memcpy(kd + n, kde, 8); memcpy(kd + n + 8, a->gtk, 16); n += 24;
        if (n % 8) { kd[n++] = 0xDD; while (n % 8) kd[n++] = 0; }
        aes_setkey(&kek, a->ptk.kek, 16);
        int wl = aes_wrap(&kek, kd, n, w);
        a->hs = 3;
        ap_key_frame(a, 0x0008 | 0x0040 | 0x0080 | 0x0100 | 0x0200 | 0x1000, w, wl, 1, 1);
    } else if (a->hs == 3 && (info & 0x0200)) {                           /* message 4 */
        wpa_eapol_mic(a->ptk.kck, key_ver(a), tmp, len, mic);
        if (memcmp(mic, e + 81, 16)) return;
        aes_setkey(&a->tk, a->ptk.tk, 16);
        a->keys = 1; a->hs = 4; a->tx_pn = 0; a->rx_pn = 0;
    }
}

/* ---- the LAN behind each access point: ARP, DHCP, ping ---------------------------------------- */
static u32 ap_ip(sim_ap *a) { return IP4(10, 77, a->bssid[5], 1); }
static void ap_ip_out(sim_ap *a, u8 proto, u32 dst, const u8 *payload, int len)
{
    u8 p[1500];
    if (len > 1400) return;
    memset(p, 0, 20);
    p[0] = 0x45; put16(p + 2, (u16)(20 + len)); p[8] = 64; p[9] = proto;
    put32(p + 12, ap_ip(a)); put32(p + 16, dst);
    put16(p + 10, csum_fold(csum_add(0, p, 20)));
    memcpy(p + 20, payload, (size_t)len);
    ap_send_eth(a, dev.mac, 0x0800, p, 20 + len, 0);
}
static void ap_lan(sim_ap *a, u16 type, const u8 *p, int len)
{
    u8 r[600];
    if (type == 0x0806 && len >= 28 && get16(p + 6) == 1 && get32(p + 24) == ap_ip(a)) {
        memcpy(r, "\x00\x01\x08\x00\x06\x04\x00\x02", 8);
        memcpy(r + 8, a->bssid, 6); put32(r + 14, ap_ip(a)); memcpy(r + 18, p + 8, 10);
        ap_send_eth(a, dev.mac, 0x0806, r, 28, 0);
    }
    if (type != 0x0800 || len < 28 || (p[0] >> 4) != 4) return;
    int ihl = (p[0] & 15) * 4;
    const u8 *l4 = p + ihl;
    int l4len = len - ihl;
    if (p[9] == 1 && l4[0] == 8 && get32(p + 16) == ap_ip(a) && l4len <= 1400) {          /* ping */
        memcpy(r, l4, (size_t)l4len);
        r[0] = 0; r[2] = r[3] = 0;
        put16(r + 2, csum_fold(csum_add(0, r, (size_t)l4len)));
        ap_ip_out(a, 1, get32(p + 12), r, l4len);
    }
    if (p[9] == 17 && l4len >= 8 + 240 && get16(l4 + 2) == 67) {                           /* DHCP */
        const u8 *m = l4 + 8;
        int mtype = 0;
        for (int i = 240; i + 2 < l4len - 8 && m[i] != 255; i += 2 + m[i + 1]) if (m[i] == 53) mtype = m[i + 2];
        if (mtype != 1 && mtype != 3) return;
        u8 *d = r + 8;
        memset(r, 0, sizeof r);
        d[0] = 2; d[1] = 1; d[2] = 6; memcpy(d + 4, m + 4, 4); put16(d + 10, 0x8000);
        put32(d + 16, IP4(10, 77, a->bssid[5], 100)); put32(d + 20, ap_ip(a)); memcpy(d + 28, m + 28, 16);
        put32(d + 236, 0x63825363);
        u8 *o = d + 240;
        *o++ = 53; *o++ = 1; *o++ = (u8)(mtype == 1 ? 2 : 5);
        *o++ = 54; *o++ = 4; put32(o, ap_ip(a)); o += 4;
        *o++ = 51; *o++ = 4; put32(o, 3600); o += 4;
        *o++ = 1; *o++ = 4; put32(o, 0xFFFFFF00); o += 4;
        *o++ = 3; *o++ = 4; put32(o, ap_ip(a)); o += 4;
        *o++ = 6; *o++ = 4; put32(o, ap_ip(a)); o += 4;
        *o++ = 255;
        int dl = 300;
        put16(r, 67); put16(r + 2, 68); put16(r + 4, (u16)(8 + dl));
        ap_ip_out(a, 17, 0xFFFFFFFF, r, 8 + dl);
    }
}

/* ---- frames from the station --------------------------------------------------------------------- */
static void ap_rx(sim_ap *a, const u8 *frame, int len)
{
    static u8 f[2400];
    u8 r[400];
    if (len > (int)sizeof f) return;
    memcpy(f, frame, (size_t)len);
    u16 fc = le16(f), kind = FC_KIND(fc);
    const u8 *sa = f + 10;
    if (kind == FC_AUTH && len >= 30) {
        u16 alg = le16(f + 24), trans = le16(f + 26), status = le16(f + 28);
        int n = ap_hdr(a, r, FC_AUTH, sa, NULL);
        a->assoc = a->keys = 0; a->hs = 0;
        if (alg == 0 && a->sec != 2) { wle16(r + n, 0); wle16(r + n + 2, 2); wle16(r + n + 4, 0); a->authed = 1; to_sta(a, r, n + 6); }
        else if (alg == 3 && a->sec == 2 && trans == 1) {
            if (sae_init(&a->sae, a->bssid, sa, sim_pass, (const u8 *)a->ssid, (int)strlen(a->ssid), status == 126) < 0 || sae_rx_commit(&a->sae, f + 30, len - 30) < 0) return;
            wle16(r + n, 3); wle16(r + n + 2, 1); wle16(r + n + 4, status);
            n += 6; n += sae_build_commit(&a->sae, r + n);
            to_sta(a, r, n);
        } else if (alg == 3 && a->sec == 2 && trans == 2) {
            if (sae_rx_confirm(&a->sae, f + 30, len - 30) < 0) return;    /* wrong password: silence, like real access points */
            memcpy(a->pmk, a->sae.pmk, 32);
            wle16(r + n, 3); wle16(r + n + 2, 2); wle16(r + n + 4, 0);
            n += 6; n += sae_build_confirm(&a->sae, r + n);
            a->authed = 1;
            to_sta(a, r, n);
        }
    } else if ((kind == FC_ASSOC_REQ || kind == FC_REASSOC_REQ) && a->authed) {
        const u8 *ies = f + (kind == FC_ASSOC_REQ ? 28 : 34);
        int il = len - (int)(ies - f);
        const u8 *rsn = il > 0 ? wifi_ie_find(ies, il, IE_RSN) : NULL;
        a->akm = rsn && rsn[1] >= 18 ? rsn[19] : 0;
        int n = ap_hdr(a, r, kind == FC_ASSOC_REQ ? FC_ASSOC_RESP : FC_REASSOC_RESP, sa, NULL);
        wle16(r + n, (u16)(CAP_ESS | (a->sec ? CAP_PRIVACY : 0))); wle16(r + n + 2, 0); wle16(r + n + 4, 0xC001);
        n += 6; n += ap_ies(a, r + n);
        a->assoc = 1; a->keys = 0; a->replay = 0;
        to_sta(a, r, n);
        if (a->sec) ap_m1(a);
    } else if (kind == FC_DEAUTH || kind == FC_DISASSOC) { a->authed = a->assoc = a->keys = 0; a->hs = 0; }
    else if ((fc & FC_TYPE_MASK) == FC_TYPE_DATA && (fc & FC_TODS) && a->assoc && !(fc & 0x0040)) {
        int hl = wifi_hdrlen(f, len);
        if (hl < 0) return;
        if (fc & FC_PROTECTED) {
            u64 pn;
            if (!a->keys || (len = ccmp_decrypt(&a->tk, f, len, hl, &pn)) < 0 || pn <= a->rx_pn) return;
            a->rx_pn = pn;
        } else if (a->keys) return;
        if (len < hl + 8 || memcmp(f + hl, "\xAA\xAA\x03\x00\x00\x00", 6)) return;
        u16 type = get16(f + hl + 6);
        if (type == 0x888E) ap_eapol(a, f + hl + 8, len - hl - 8);
        else if (!a->sec || a->keys) ap_lan(a, type, f + hl + 8, len - hl - 8);
    }
}

/* ---- the driver -------------------------------------------------------------------------------------- */
static int op_scan(wifi_dev *d, const wifi_scan_req *r) { (void)d; (void)r; scan_pending = 1; next_beacon = 0; scan_until = tick_ms() + 300; return 0; }
static int op_join(wifi_dev *d, const wifi_bss *b)
{
    (void)d;
    cur = NULL;
    for (int i = 0; i < NAP; i++) if (!memcmp(aps[i].bssid, b->bssid, 6)) cur = &aps[i];
    return cur ? 0 : -1;
}
static int op_set_assoc(wifi_dev *d, const wifi_bss *b, int assoc, u16 aid) { (void)d; (void)b; (void)assoc; (void)aid; return 0; }
static int op_leave(wifi_dev *d) { (void)d; if (cur) cur->authed = cur->assoc = cur->keys = 0; cur = NULL; return 0; }
static int op_tx(wifi_dev *d, const u8 *f, int len, u32 flags)
{
    (void)d; (void)flags;
    if (FC_KIND(le16(f)) == FC_PROBE_REQ) return 0;
    NET_LOCK();                                                           /* data frames come from other threads */
    if (cur && !memcmp(f + 4, cur->bssid, 6)) ap_rx(cur, f, len);
    NET_UNLOCK();
    return 0;
}
static void op_service(wifi_dev *d)
{
    u64 now = tick_ms();
    static u8 one[1600];
    if (now >= next_beacon) {
        next_beacon = now + 100;
        NET_LOCK();
        if (scan_pending) for (int i = 0; i < NAP; i++) ap_beacon(&aps[i], NULL);
        else if (cur) ap_beacon(cur, NULL);
        NET_UNLOCK();
    }
    for (;;) {
        wifi_rxinfo ri = { 0, 0, 0, 0, (u32)now * 1000 };
        int len = 0;
        NET_LOCK();
        if (qt != qh) { len = q[qt].len; memcpy(one, q[qt].d, (size_t)len); ri.rssi = q[qt].rssi; ri.chan = q[qt].chan; ri.band = (u8)(ri.chan > 14); qt = (qt + 1) % 32; }
        NET_UNLOCK();
        if (!len) break;
        wifi_rx(d, one, len, &ri);
    }
    if (scan_pending && now >= scan_until) { scan_pending = 0; wifi_scan_done(d); }
}
static const wifi_ops sim_ops = { op_scan, NULL, op_join, op_set_assoc, op_leave, op_tx, NULL, NULL, op_service, NULL };

static wifi_dev *sim_start(void *arg)
{
    static const u8 mac[6] = { 0x02, 0x50, 0x4F, 0x52, 0x54, 0x57 };
    (void)arg;
    memset(&dev, 0, sizeof dev);
    dev.ops = &sim_ops; dev.name = "Portals virtual Wi-Fi adapter (simulated networks)";
    memcpy(dev.mac, mac, 6);
    dev.caps.bands = 3; dev.caps.ht = 1; dev.caps.ht_cap = 0x002C; dev.caps.ht_ampdu = 0x17; dev.caps.ht_mcs[0] = 0xFF; dev.caps.streams = 1;
    for (int i = 0; i < NAP; i++) {
        dev.caps.chans[i].chan = aps[i].chan; dev.caps.chans[i].band = aps[i].chan > 14;
        wpa_psk_to_pmk(sim_pass, (const u8 *)aps[i].ssid, (int)strlen(aps[i].ssid), aps[i].pmk);
        wifi_random(aps[i].gtk, 16);
    }
    dev.caps.n_chans = NAP;
    if (wifi_attach(&dev) < 0) return NULL;
    kprintf("[wifi] virtual adapter up: networks Portals-Open, Portals-WPA2 and Portals-WPA3 (passphrase \"%s\")\n", sim_pass);
    return &dev;
}

void wifisim_create(void) { wifi_kernel_add_adapter("Portals virtual Wi-Fi adapter", sim_start, NULL); }
