/*
 * sta.c - the 802.11 station: scanning, authentication, association, the
 * key handshakes (wpa.c / sae.c do the cryptography), the data path between
 * the driver and the TCP/IP stack ("wlan0"), reconnecting, basic roaming and
 * basic power save.
 *
 *   DISCONNECTED -> SCANNING -> JOINING -> AUTHENTICATING -> ASSOCIATING
 *        ^                                                        |
 *        |                 (open network) ------------------------+--> CONNECTED
 *        +-- failure / deauth / beacon loss                       v
 *                                                            HANDSHAKE (4-way)
 *
 * wifi_run() is called by the wifi thread (kernel) or the test loop (host):
 * it lets the driver deliver received frames (wifi_rx), takes requests from
 * other threads and runs the timers. Driver calls that may block (join,
 * set_assoc, scan) are made from here, never under the network stack's lock.
 */
#include "ieee80211.h"

const char *wifi_state_names[] = { "disconnected", "scanning", "joining", "authenticating", "associating", "4-way handshake", "connected" };
const char *wifi_err_names[] = { "ok", "network not found", "authentication timed out", "authentication rejected",
    "association timed out", "association rejected", "key handshake timed out (wrong passphrase?)", "deauthenticated by the access point",
    "connection lost (no beacons)", "security type not supported", "driver error", "disconnected by the user", "wrong passphrase" };
int wifi_verbose;
extern int wifi_ht_mode;

static wifi_dev *primary;
wifi_dev *wifi_primary(void) { return primary; }

#define AUTH_TIMEOUT_MS   500
#define AUTH_TRIES        4
#define HANDSHAKE_MS      6000
#define SCAN_TIMEOUT_MS   15000
#define BEACON_LOSS_MS    8000
#define BSS_MAX_AGE_MS    60000
#define ROAM_RSSI         (-72)
#define ROAM_MARGIN       8

static const char *mac_str(const u8 *m, char *b) { fmt_snprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]); return b; }
static void set_state(wifi_dev *d, int st)
{
    if (d->state != st) WDBG("state %s -> %s\n", wifi_state_names[d->state], wifi_state_names[st]);
    d->state = st;
    d->state_at = ng_now_ms();
    if (d->on_change) d->on_change(d);
}
static u16 next_seq(u16 *s) { *s = (u16)((*s + 1) & 0xFFF); return *s; }

/* ---- transmit ------------------------------------------------------------------- */
static int robust_mgmt(const u8 *f, int len)
{
    u16 k = FC_KIND(le16(f));
    if (k == FC_DEAUTH || k == FC_DISASSOC) return 1;
    if (k == FC_ACTION && len > 24) { u8 c = f[24]; return c != 4 && c != 7 && c != 11 && c != 15 && c != 127; }   /* public, HT, unprotected... */
    return 0;
}

static int tx_mgmt(wifi_dev *d, u8 *f, int n)
{
    if (d->mfp && d->ptk.valid && robust_mgmt(f, n) && !(f[4] & 1)) {
        NET_LOCK();
        n = ccmp_encrypt(&d->ptk.aes, f, n, 24, ++d->ptk.tx_pn, 0);
        NET_UNLOCK();
    }
    d->last_tx = ng_now_ms();
    return d->ops->tx(d, f, n, WIFI_TX_MGMT);
}

static void send_null(wifi_dev *d, int pm)
{
    u8 f[32];
    int n = wifi_build_hdr(f, (u16)(FC_NULLFUNC | FC_TODS | (pm ? FC_PM : 0)), d->bss.bssid, d->mac, d->bss.bssid, next_seq(&d->seq_mgmt));
    d->ops->tx(d, f, n, 0);
}

/* One Ethernet frame to the AP. Called with the network stack's lock held (the
 * netif's tx) or by the wifi thread (EAPOL), which takes the lock here: the
 * packet number and the key are only ever touched under it. */
int wifi_send_eth(wifi_dev *d, const u8 *eth, int len, int eapol)
{
    static u8 buf[WIFI_FRAME_MAX];                            /* only used under the lock (kernel stacks are small) */
    int hdrlen, r;
    if (len < 14 || len > 1514 + 4) return -1;
    NET_LOCK();
    if (d->state < WIFI_HANDSHAKE || (!eapol && d->state != WIFI_CONNECTED)) { NET_UNLOCK(); return -1; }
    if (d->ps_dozing) { send_null(d, 0); d->ps_dozing = 0; }
    int protect = d->ptk.valid;
    int n = wifi_eth_to_80211(buf, eth, len, d->bss.bssid, d->bss.wmm, 0, next_seq(&d->seq_data), protect, &hdrlen);
    if (n > 0 && protect) {
        if (!d->ptk.hw) n = ccmp_encrypt(&d->ptk.aes, buf, n, hdrlen, ++d->ptk.tx_pn, 0);
        else {                                               /* the device encrypts: we only number the packet */
            u64 pn = ++d->ptk.tx_pn;
            memmove(buf + hdrlen + 8, buf + hdrlen, (size_t)(n - hdrlen));
            u8 *h = buf + hdrlen;
            h[0] = (u8)pn; h[1] = (u8)(pn >> 8); h[2] = 0; h[3] = 0x20;
            h[4] = (u8)(pn >> 16); h[5] = (u8)(pn >> 24); h[6] = (u8)(pn >> 32); h[7] = (u8)(pn >> 40);
            n += 8;
        }
    }
    r = n > 0 ? d->ops->tx(d, buf, n, eapol ? WIFI_TX_EAPOL : 0) : -1;
    if (r == 0) { d->tx_data++; d->last_tx = ng_now_ms(); d->ps_idle_since = d->last_tx; } else d->tx_fail++;
    NET_UNLOCK();
    return r;
}

static int nif_tx(netif *nif, const void *frame, int len)
{
    wifi_dev *d = nif->drv;
    if (d->state != WIFI_CONNECTED) return -1;
    return wifi_send_eth(d, frame, len, 0);
}

/* ---- A-MPDU receive: block ack sessions and the reordering buffer ------------------
 * The access point asks (ADDBA request) to send us aggregates on a TID. If the
 * device can acknowledge them (wifi_ops.ampdu_rx - BlockAck frames are sent by
 * hardware/firmware within microseconds, never by us), we agree. From then on
 * frames of that TID may arrive out of order (a retransmitted one after its
 * successors): they wait here, already decrypted, until the gap closes, the
 * window moves past it, a BlockAckReq says so, or 100 ms pass. The CCMP packet
 * number is checked when a frame LEAVES the buffer - in sequence order, as the
 * standard wants - so a replayed frame is still caught. */
static void rx_deliver(wifi_dev *d, u8 *f, int len, int hdrlen, int have_pn, u64 pn);

static void ba_free(wifi_dev *d, int tid)                    /* forget everything; nothing is delivered */
{
    wifi_ba *b = &d->ba[tid];
    for (int i = 0; i < WIFI_BA_WIN; i++) if (b->slot[i].f) kfree(b->slot[i].f);
    memset(b, 0, sizeof *b);
}
static void ba_free_all(wifi_dev *d) { for (int t = 0; t < 8; t++) ba_free(d, t); }

static void ba_pop(wifi_dev *d, wifi_ba *b)                  /* deliver (if there) and step over the head */
{
    wifi_ba_slot *sl = &b->slot[b->head % b->win], s = *sl;
    b->head = (u16)((b->head + 1) & 0xFFF);
    if (!s.f) return;
    memset(sl, 0, sizeof *sl);
    b->stored--;
    rx_deliver(d, s.f, s.len, s.hdrlen, s.has_pn, s.pn);       /* may end the connection: b->active is checked by the callers */
    kfree(s.f);
}

/* move the window's start to new_head (frames before it leave now, holes are given up), then let what is in order go */
static void ba_advance(wifi_dev *d, int tid, u16 new_head)
{
    wifi_ba *b = &d->ba[tid];
    int n = (new_head - b->head) & 0xFFF;
    for (int i = 0; i < n && i < b->win && b->active; i++) ba_pop(d, b);
    if (!b->active) return;
    b->head = new_head;
    while (b->active && b->slot[b->head % b->win].f) ba_pop(d, b);
    if (b->active) b->hole_since = b->stored ? ng_now_ms() : 0;
}

static void ba_input(wifi_dev *d, int tid, u16 sn, u8 *f, int len, int hdrlen, int have_pn, u64 pn)
{
    wifi_ba *b = &d->ba[tid];
    int off = (sn - b->head) & 0xFFF;
    if (off >= 2048) { d->rx_ba_dup++; return; }             /* before the window: delivered or given up already */
    if (off >= b->win) { ba_advance(d, tid, (u16)((sn - b->win + 1) & 0xFFF)); if (!b->active) return; off = (sn - b->head) & 0xFFF; }
    wifi_ba_slot *sl = &b->slot[sn % b->win];
    if (sl->f) { d->rx_ba_dup++; return; }
    if (off == 0 && !b->stored) {                            /* the usual case: in order, nothing waiting */
        b->head = (u16)((sn + 1) & 0xFFF);
        rx_deliver(d, f, len, hdrlen, have_pn, pn);
        return;
    }
    sl->f = kmalloc((size_t)len);
    if (!sl->f) { d->rx_dropped++; return; }
    memcpy(sl->f, f, (size_t)len);
    sl->len = (u16)len; sl->hdrlen = (u8)hdrlen; sl->has_pn = (u8)have_pn; sl->pn = pn;
    b->stored++;
    if (off) d->rx_reordered++;
    if (off == 0) ba_advance(d, tid, b->head);
    else if (!b->hole_since) b->hole_since = ng_now_ms();
}

static void ba_timer(wifi_dev *d, u64 now)
{
    for (int t = 0; t < 8; t++) {
        wifi_ba *b = &d->ba[t];
        if (!b->active || !b->stored || !b->hole_since || now - b->hole_since < 100) continue;
        int i = 1;
        while (i < b->win && !b->slot[(b->head + i) % b->win].f) i++;
        d->rx_ba_timeout++;
        WDBG("block ack TID %d: gave up waiting for %d frame(s) from sequence %d\n", t, i, b->head);
        ba_advance(d, t, (u16)((b->head + i) & 0xFFF));
    }
}

static void ba_stop(wifi_dev *d, int tid, int deliver)
{
    wifi_ba *b = &d->ba[tid];
    if (!b->active) return;
    if (deliver && b->stored) ba_advance(d, tid, (u16)((b->head + b->win) & 0xFFF));
    ba_free(d, tid);
    if (d->ops->ampdu_rx) d->ops->ampdu_rx(d, tid, 0, 0, 0);
}

/* a BlockAckReq (control frame): the sender will not retransmit anything before this sequence number */
static void rx_bar(wifi_dev *d, const u8 *f, int len)
{
    if (len < 20 || d->state != WIFI_CONNECTED || memcmp(f + 10, d->bss.bssid, 6) || memcmp(f + 4, d->mac, 6)) return;
    u16 ctl = le16(f + 16), ssn = le16(f + 18) >> 4;
    int tid = ctl >> 12;
    if ((ctl & 0x0006) == 0x0006 || tid >= 8 || !d->ba[tid].active) return;      /* multi-TID variants: not used with us */
    if (((ssn - d->ba[tid].head) & 0xFFF) < 2048) ba_advance(d, tid, ssn);
}

/* ---- link up / down ------------------------------------------------------------- */
static void clear_keys(wifi_dev *d)
{
    NET_LOCK();
    tls_wipe(&d->ptk, sizeof d->ptk);
    tls_wipe(d->gtk, sizeof d->gtk);
    tls_wipe(d->igtk, sizeof d->igtk);
    d->keys_installed = 0;
    memset(d->last_seq_valid, 0, sizeof d->last_seq_valid);
    NET_UNLOCK();
    ba_free_all(d);
    if (d->ops->set_key) d->ops->set_key(d, 1, 0, NULL, 0, NULL);          /* key NULL: remove all */
    tls_wipe(&d->wpa, sizeof d->wpa);
    if (d->sae) { tls_wipe(d->sae, sizeof *d->sae); kfree(d->sae); d->sae = NULL; }
}

static void link_down(wifi_dev *d, int keep_address)
{
    clear_keys(d);
    d->ps_on = d->ps_dozing = 0;
    d->aid = 0; d->roam_pending = 0;
    if (d->nif && !keep_address) {
        NET_LOCK();
        d->nif->ip = d->nif->mask = d->nif->gw = d->nif->dns = 0;
        if (d->nif->dhcp) { kfree(d->nif->dhcp); d->nif->dhcp = NULL; }
        NET_UNLOCK();
    }
}

static void link_up(wifi_dev *d)
{
    char m[18];
    u64 now = ng_now_ms();
    d->last_beacon = d->last_rx = now;
    d->rssi_avg = d->bss.rssi;
    d->low_rssi_since = 0;
    d->reconnect_tries = 0;
    d->last_error = WIFI_OK;
    WLOG("connected to \"%s\" (%s, channel %d, %d dBm, %s%s)\n", d->bss.ssid, mac_str(d->bss.bssid, m), d->bss.channel, d->bss.rssi,
         d->akm == AKM_SAE ? "WPA3-SAE" : d->akm ? "WPA2-PSK" : "open", d->mfp ? ", protected management frames" : "");
    if (d->nif && !d->reassoc) {
        NET_LOCK();
        d->nif->ip = d->nif->mask = d->nif->gw = d->nif->dns = 0;
        dhcp_start(d->nif);
        if (net_ip6_enabled) { d->nif->ip6.rs_left = 3; d->nif->ip6.rs_at = now + 50; }
        NET_UNLOCK();
    }
    d->reassoc = 0;
    set_state(d, WIFI_CONNECTED);
    if (d->ps_wanted) wifi_set_power_save(d, 1);
}

static void schedule_reconnect(wifi_dev *d, int err)
{
    static const u16 backoff[] = { 200, 1000, 2000, 5000, 10000, 30000 };
    u64 now = ng_now_ms();
    d->reconnect_at = 0;
    if (!d->have_prof || !d->auto_reconnect || err == WIFI_ERR_USER || err == WIFI_ERR_UNSUPPORTED) return;
    if ((err == WIFI_ERR_HANDSHAKE_TIMEOUT || err == WIFI_ERR_WRONG_KEY) && d->reconnect_tries >= 1) {
        d->last_error = WIFI_ERR_WRONG_KEY;                  /* twice in a row: do not hammer the AP */
        WLOG("giving up on \"%s\": the passphrase seems to be wrong\n", d->prof.ssid);
        d->have_prof = 0;
        return;
    }
    int i = d->reconnect_tries < 5 ? d->reconnect_tries : 5;
    d->reconnect_tries++;
    d->reconnect_at = now + backoff[i];
}

/* a connection attempt failed, or the connection is gone */
static void fail(wifi_dev *d, int err, u16 code)
{
    char m[18];
    int was = d->state;
    d->last_error = err;
    if (err == WIFI_ERR_AUTH_REJECTED || err == WIFI_ERR_ASSOC_REJECTED) d->last_status = code; else d->last_reason = code;
    if (was >= WIFI_JOINING)
        WLOG("%s \"%s\" (%s): %s (code %d)\n", was == WIFI_CONNECTED ? "lost" : "could not connect to", d->bss.ssid,
             mac_str(d->bss.bssid, m), wifi_err_names[err], code);
    else if (err != WIFI_ERR_USER) WLOG("\"%s\": %s\n", d->prof.ssid, wifi_err_names[err]);
    if (was == WIFI_CONNECTED) d->reconnects++;
    link_down(d, 0);
    if (was >= WIFI_JOINING && d->ops->leave) d->ops->leave(d);
    d->reassoc = 0;
    set_state(d, WIFI_DISCONNECTED);
    schedule_reconnect(d, err);
}

/* ---- scanning --------------------------------------------------------------------- */
static void ht_cap_ie(wifi_dev *d, u8 *c)
{
    memset(c, 0, 26);
    wle16(c, d->caps.ht_cap); c[2] = d->caps.ht_ampdu; memcpy(c + 3, d->caps.ht_mcs, 16);
}

static int start_scan(wifi_dev *d, const u8 *ssid, int ssid_len, int internal)
{
    if (d->scanning) return 0;
    wifi_scan_req *r = &d->scan_req;
    memset(r, 0, sizeof *r);
    if (ssid_len) { r->n_ssids = 1; memcpy(r->ssids[0].ssid, ssid, (size_t)ssid_len); r->ssids[0].len = (u8)ssid_len; }
    r->dwell_active_ms = 40; r->dwell_passive_ms = 110;
    d->scan_started = ng_now_ms();
    /* the channels, with what the regulatory rules allow right now (scan.c) */
    for (int i = 0; i < d->caps.n_chans && i < WIFI_MAX_CHANNELS; i++) {
        r->chans[i] = d->caps.chans[i];
        if (wifi_chan_active_now(d, &d->caps.chans[i], d->scan_started)) r->chans[i].flags &= (u8)~WIFI_CHAN_PASSIVE;
    }
    r->n_chans = d->caps.n_chans;
    d->scan_internal = internal;
    if (d->ops->scan) {
        if (d->ops->scan(d, r) < 0) { WLOG("the driver could not start a scan\n"); return -1; }
    } else if (d->ops->set_channel) {
        d->soft_scan_idx = -1; d->soft_scan_next = 0;         /* stepped in wifi_run */
    } else return -1;
    d->scanning = 1;
    return 0;
}

void wifi_scan_done(wifi_dev *d)
{
    if (!d->scanning) return;
    d->scanning = 0;
    d->scan_seq++;
    d->scan_done_at = ng_now_ms();
    NET_LOCK();
    wifi_bss_expire(d, d->scan_done_at, BSS_MAX_AGE_MS);
    NET_UNLOCK();
    WDBG("scan finished: %d networks\n", d->n_bss);
    if (d->on_change) d->on_change(d);
}

static void soft_scan_step(wifi_dev *d, u64 now)
{
    if (now < d->soft_scan_next) return;
    d->soft_scan_idx++;
    if (d->soft_scan_idx >= d->scan_req.n_chans) {
        if (d->state >= WIFI_JOINING) d->ops->set_channel(d, d->bss.channel, d->bss.band);
        wifi_scan_done(d);
        return;
    }
    wifi_chan *c = &d->scan_req.chans[d->soft_scan_idx];
    d->ops->set_channel(d, c->chan, c->band);
    int passive = d->scan_req.passive || (c->flags & WIFI_CHAN_PASSIVE);
    if (!passive) {
        u8 f[200], ht[26];
        ht_cap_ie(d, ht);
        for (int i = 0; i < (d->scan_req.n_ssids ? d->scan_req.n_ssids : 1); i++) {
            int n = wifi_build_probe_req(f, d->mac, d->scan_req.ssids[i].ssid, d->scan_req.n_ssids ? d->scan_req.ssids[i].len : 0,
                                         c->band, next_seq(&d->seq_mgmt), d->caps.ht ? ht : NULL);
            d->ops->tx(d, f, n, WIFI_TX_MGMT | WIFI_TX_NOACK);
        }
    }
    d->soft_scan_next = now + (u64)(passive ? d->scan_req.dwell_passive_ms : d->scan_req.dwell_active_ms);
}

/* ---- connecting --------------------------------------------------------------------- */
static void send_auth(wifi_dev *d)
{
    u8 f[600], body[400];
    int n, bl = 0;
    if (d->akm == AKM_SAE && d->sae) {
        if (d->auth_trans <= 1) {
            bl = sae_build_commit(d->sae, body);
            n = wifi_build_auth(f, d->bss.bssid, d->mac, 3, 1, d->sae->h2e ? 126 : 0, body, bl, next_seq(&d->seq_mgmt));
        } else {
            bl = sae_build_confirm(d->sae, body);
            n = wifi_build_auth(f, d->bss.bssid, d->mac, 3, 2, 0, body, bl, next_seq(&d->seq_mgmt));
        }
    } else n = wifi_build_auth(f, d->bss.bssid, d->mac, 0, 1, 0, NULL, 0, next_seq(&d->seq_mgmt));
    tx_mgmt(d, f, n);
    d->timer_at = ng_now_ms() + AUTH_TIMEOUT_MS * (d->akm == AKM_SAE ? 4 : 1);
}

static void send_assoc(wifi_dev *d)
{
    u8 f[600];
    int n = wifi_build_assoc_req(f, d, &d->bss, d->our_rsn, d->our_rsn_len, d->reassoc ? d->prev_bssid : NULL, d->use_rsnxe, next_seq(&d->seq_mgmt));
    tx_mgmt(d, f, n);
    d->timer_at = ng_now_ms() + AUTH_TIMEOUT_MS;
}

/* Can we join this BSS with this profile? Chooses the AKM. 0 or a WIFI_ERR_*. */
static int choose_security(wifi_dev *d, const wifi_bss *b)
{
    const wifi_profile *p = &d->prof;
    d->akm = 0; d->mfp = 0; d->use_rsnxe = 0; d->our_rsn_len = 0;
    if (b->sec == WIFI_SEC_OPEN) return (p->have_pmk || p->password[0]) && p->sec != WIFI_SEC_OPEN && p->sec != 0xFF ? WIFI_ERR_UNSUPPORTED : 0;
    if (b->sec != WIFI_SEC_WPA2_PSK && b->sec != WIFI_SEC_WPA3_SAE) return WIFI_ERR_UNSUPPORTED;
    if (!(b->pairwise & (1u << CIPHER_CCMP)) || b->group != CIPHER_CCMP) return WIFI_ERR_UNSUPPORTED;   /* TKIP group / GCMP only */
    int sae_ok = (b->akms & (1u << AKM_SAE)) && p->password[0];
    if (sae_ok) { d->akm = AKM_SAE; d->mfp = 1; d->use_rsnxe = b->sae_h2e; }
    else if ((b->akms & (1u << AKM_PSK)) && !b->mfpr && p->have_pmk) d->akm = AKM_PSK;
    else if ((b->akms & (1u << AKM_PSK_SHA256)) && p->have_pmk) { d->akm = AKM_PSK_SHA256; d->mfp = b->mfpc; }
    else if ((b->akms & (1u << AKM_PSK)) && p->have_pmk) { d->akm = AKM_PSK; d->mfp = 1; }
    else return p->have_pmk || p->password[0] ? WIFI_ERR_UNSUPPORTED : WIFI_ERR_WRONG_KEY;
    if (d->mfp && !b->mfpc) return WIFI_ERR_UNSUPPORTED;
    if (d->mfp && b->group_mgmt && b->group_mgmt != CIPHER_BIP) return WIFI_ERR_UNSUPPORTED;
    d->our_rsn_len = wifi_build_rsn_ie(d->our_rsn, b, d->akm, d->mfp, NULL);
    return 0;
}

static void start_join(wifi_dev *d, const wifi_bss *b)
{
    char m[18];
    d->bss = *b;
    int err = choose_security(d, b);
    if (err) { set_state(d, WIFI_JOINING); fail(d, err, 0); return; }
    WLOG("joining \"%s\" (%s, channel %d, %d dBm, %s)\n", b->ssid, mac_str(b->bssid, m), b->channel, b->rssi, wifi_sec_names[b->sec]);
    set_state(d, WIFI_JOINING);
    if (d->ops->join && d->ops->join(d, &d->bss) < 0) { fail(d, WIFI_ERR_DRIVER, 0); return; }
    d->auth_trans = 1;
    if (d->akm == AKM_SAE) {
        d->sae = kmalloc(sizeof *d->sae);
        if (!d->sae || sae_init(d->sae, d->mac, b->bssid, d->prof.password, b->ssid, b->ssid_len, b->sae_h2e) < 0) { fail(d, WIFI_ERR_UNSUPPORTED, 0); return; }
    }
    d->tries = 0;
    set_state(d, WIFI_AUTHENTICATING);
    send_auth(d);
}

static void begin_connect(wifi_dev *d)
{
    u64 now = ng_now_ms();
    wifi_bss *b = wifi_bss_best(d, d->prof.ssid, d->prof.ssid_len, d->prof.have_bssid ? d->prof.bssid : NULL, NULL);
    d->reconnect_at = 0;
    if (b && now - b->last_seen < 5000 && !d->scanning) { start_join(d, b); return; }
    set_state(d, WIFI_SCANNING);
    d->tries = 0;
    if (start_scan(d, d->prof.ssid, d->prof.ssid_len, 1) < 0) fail(d, WIFI_ERR_DRIVER, 0);
}

static void local_disconnect(wifi_dev *d, u16 reason)
{
    if (d->state >= WIFI_AUTHENTICATING) {
        u8 f[64];
        int n = wifi_build_deauth(f, FC_DEAUTH, d->bss.bssid, d->mac, reason, next_seq(&d->seq_mgmt));
        tx_mgmt(d, f, n);
    }
}

/* ---- receive: management ------------------------------------------------------------- */
static void handshake_done(wifi_dev *d);

static void rx_auth(wifi_dev *d, const u8 *f, int len)
{
    if (d->state != WIFI_AUTHENTICATING || len < 30 || memcmp(f + 10, d->bss.bssid, 6)) return;
    u16 alg = le16(f + 24), trans = le16(f + 26), status = le16(f + 28);
    const u8 *body = f + 30;
    int bl = len - 30;
    if (alg == 3 && d->akm == AKM_SAE && d->sae) {
        if (trans == 1 && status == 76 && bl >= 2) {                         /* anti-clogging token requested */
            int tl = bl - 2;
            if (tl > (int)sizeof d->sae->token) return;
            memcpy(d->sae->token, body + 2, (size_t)tl); d->sae->token_len = tl;
            d->auth_trans = 1; send_auth(d);
            return;
        }
        if (trans == 1 && (status == 0 || status == 126)) {
            if (d->auth_trans >= 2) return;                                  /* a repeated commit */
            if (sae_rx_commit(d->sae, body, bl) < 0) { local_disconnect(d, 1); fail(d, WIFI_ERR_AUTH_REJECTED, 1); return; }
            d->auth_trans = 2; d->tries = 0;
            send_auth(d);
            return;
        }
        if (trans == 2 && status == 0) {
            if (d->auth_trans != 2 || sae_rx_confirm(d->sae, body, bl) < 0) {
                WLOG("SAE confirm did not verify: wrong password\n");
                local_disconnect(d, 1); fail(d, WIFI_ERR_WRONG_KEY, 15);
                return;
            }
            goto authenticated;
        }
        fail(d, status == 15 || status == 1 ? WIFI_ERR_WRONG_KEY : WIFI_ERR_AUTH_REJECTED, status);
        return;
    }
    if (alg != 0 || trans != 2 || d->akm == AKM_SAE) return;
    if (status) { fail(d, WIFI_ERR_AUTH_REJECTED, status); return; }
authenticated:
    d->tries = 0;
    set_state(d, WIFI_ASSOCIATING);
    send_assoc(d);
}

static void rx_assoc_resp(wifi_dev *d, const u8 *f, int len)
{
    if (d->state != WIFI_ASSOCIATING || len < 30 || memcmp(f + 10, d->bss.bssid, 6)) return;
    u16 status = le16(f + 26);
    if (status) { fail(d, WIFI_ERR_ASSOC_REJECTED, status); return; }
    d->aid = le16(f + 28) & 0x3FFF;
    if (d->ops->set_assoc && d->ops->set_assoc(d, &d->bss, 1, d->aid) < 0) { local_disconnect(d, 3); fail(d, WIFI_ERR_DRIVER, 0); return; }
    if (!d->akm) { link_up(d); return; }
    const u8 *pmk = d->prof.pmk;
    if (d->akm == AKM_SAE) pmk = d->sae->pmk;
    wpa_sm_start(&d->wpa, pmk, 32, d->bss.bssid, d->mac, d->akm, d->mfp, d->our_rsn, d->our_rsn_len, d->bss.rsn_ie, d->bss.rsn_ie_len);
    if (d->use_rsnxe) { d->wpa.rsnxe[0] = IE_RSNX; d->wpa.rsnxe[1] = 1; d->wpa.rsnxe[2] = 0x20; d->wpa.rsnxe_len = 3; }
    set_state(d, WIFI_HANDSHAKE);
    d->timer_at = ng_now_ms() + HANDSHAKE_MS;
}

static void rx_action(wifi_dev *d, const u8 *f, int len)
{
    if (d->state < WIFI_HANDSHAKE || len < 26 || memcmp(f + 10, d->bss.bssid, 6)) return;
    u8 cat = f[24], act = f[25], r[64];
    if (cat == 3 && act == 0 && len >= 24 + 9) {
        /* ADDBA request: the AP wants to send aggregates on a TID. Yes, if the device can acknowledge them. */
        u16 param = le16(f + 27), ssn = le16(f + 31) >> 4, status = 37;       /* 37: request declined */
        int tid = (param >> 2) & 15, size = param >> 6, win = WIFI_BA_WIN;
        if (!size || size > WIFI_BA_WIN) size = WIFI_BA_WIN;
        while (win > size) win >>= 1;                         /* a power of two, so that sequence numbers map to slots across the wrap */
        if (d->state == WIFI_CONNECTED && tid < 8 && (param & 2) && d->caps.ht && wifi_ht_mode && d->bss.ht && d->ops->ampdu_rx) {
            ba_stop(d, tid, 1);
            if (d->state != WIFI_CONNECTED) return;
            if (d->ops->ampdu_rx(d, tid, 1, ssn, win) >= 0) {
                wifi_ba *b = &d->ba[tid];
                b->active = 1; b->head = ssn; b->win = (u16)win;
                d->ba_sessions++;
                status = 0;
                WDBG("block ack session on TID %d: window %d, starting at sequence %d\n", tid, win, ssn);
            }
        }
        int n = wifi_build_hdr(r, FC_ACTION, d->bss.bssid, d->mac, d->bss.bssid, next_seq(&d->seq_mgmt));
        r[n++] = 3; r[n++] = 1; r[n++] = f[26];
        wle16(r + n, status); n += 2;
        wle16(r + n, (u16)((param & 0x3F) | (status ? param & 0xFFC0 : win << 6))); n += 2;   /* A-MSDU bit, policy and TID as asked; our buffer size */
        r[n++] = f[29]; r[n++] = f[30];                       /* timeout */
        tx_mgmt(d, r, n);
    } else if (cat == 3 && act == 2 && len >= 24 + 6) {
        /* DELBA from the originator: its session towards us ends; what waits is delivered */
        u16 param = le16(f + 26);
        if ((param & 0x0800) && (param >> 12) < 8) ba_stop(d, param >> 12, 1);
    } else if (cat == 8 && act == 0 && len >= 24 + 4) {
        /* SA Query request: answer with the same transaction id */
        int n = wifi_build_hdr(r, FC_ACTION, d->bss.bssid, d->mac, d->bss.bssid, next_seq(&d->seq_mgmt));
        r[n++] = 8; r[n++] = 1; r[n++] = f[26]; r[n++] = f[27];
        tx_mgmt(d, r, n);
    }
}

static void check_tim(wifi_dev *d, const u8 *ies, int n)
{
    const u8 *t = wifi_ie_find(ies, n, IE_TIM);
    if (!t || t[1] < 4 || !d->ps_dozing) return;
    int off = t[4] & 0xFE, byte = d->aid / 8, mine = 0;
    if (byte >= off && byte - off < t[1] - 3) mine = (t[5 + byte - off] >> (d->aid & 7)) & 1;
    if (mine || ((t[4] & 1) && t[2] == 0)) {                  /* frames buffered for us, or group traffic after this DTIM */
        send_null(d, 0);
        d->ps_dozing = 0;
        d->ps_idle_since = ng_now_ms();
    }
}

static void rx_mgmt(wifi_dev *d, u8 *f, int len, const wifi_rxinfo *ri)
{
    u16 fc = le16(f), kind = FC_KIND(fc);
    u64 now = ng_now_ms();
    d->rx_mgmt++;
    if (kind == FC_BEACON || kind == FC_PROBE_RESP) {
        wifi_bss b;
        if (wifi_parse_beacon(f, len, &b, ri->chan, ri->band, ri->rssi, now) < 0) return;
        b.rx_dev_time = ri->dev_time;
        NET_LOCK();
        wifi_bss_update(d, &b);
        NET_UNLOCK();
        d->beacons++;
        if (d->state >= WIFI_HANDSHAKE && !memcmp(b.bssid, d->bss.bssid, 6)) {
            d->last_beacon = now;
            d->rssi_avg = (s8)((d->rssi_avg * 7 + ri->rssi) / 8);
            d->bss.rssi = d->rssi_avg;
            d->bss.tsf = b.tsf; d->bss.rx_dev_time = b.rx_dev_time;
            if (b.dtim_period) d->bss.dtim_period = b.dtim_period;
            if (kind == FC_BEACON) check_tim(d, f + 36, len - 36);
        }
        return;
    }
    if (memcmp(f + 4, d->mac, 6) && !(f[4] & 1)) return;
    int group = f[4] & 1;
    /* management frame protection */
    /* (a protected action frame's category is still ciphertext here: it is robust by being protected) */
    if (d->mfp && d->keys_installed && (robust_mgmt(f, len) || (kind == FC_ACTION && (fc & FC_PROTECTED))) && !memcmp(f + 10, d->bss.bssid, 6)) {
        if (!group) {
            if (!(fc & FC_PROTECTED)) { d->rx_dropped++; WDBG("unprotected %s ignored (PMF)\n", kind == FC_ACTION ? "action frame" : "deauth/disassoc"); return; }
            u64 pn;
            if (!ri->decrypted) {
                len = ccmp_decrypt(&d->ptk.aes, f, len, 24, &pn);
                if (len < 0) { d->rx_decrypt_fail++; return; }
                if (pn <= d->ptk.rx_pn[16]) { d->rx_replay++; return; }
                d->ptk.rx_pn[16] = pn;
            }
        } else {
            u64 ipn; int kid = 0, ok = 0;
            for (int i = 0; i < 2 && !ok; i++)
                if (d->igtk[i].valid && bip_verify(&d->igtk[i].aes, f, len, &ipn, &kid) && kid == d->igtk[i].keyid) {
                    if (ipn <= d->igtk[i].rx_pn[0]) { d->rx_replay++; return; }
                    d->igtk[i].rx_pn[0] = ipn; ok = 1;
                }
            if (!ok) { d->rx_dropped++; WDBG("group-addressed deauth/disassoc without a valid MMIE ignored (PMF)\n"); return; }
            len -= 18;
        }
    } else if (fc & FC_PROTECTED) return;
    switch (kind) {
    case FC_AUTH: rx_auth(d, f, len); break;
    case FC_ASSOC_RESP: case FC_REASSOC_RESP: rx_assoc_resp(d, f, len); break;
    case FC_ACTION: rx_action(d, f, len); break;
    case FC_DEAUTH: case FC_DISASSOC:
        if (d->state >= WIFI_AUTHENTICATING && len >= 26 && !memcmp(f + 10, d->bss.bssid, 6)) {
            u16 reason = le16(f + 24);
            /* thrown out in the middle of the key handshake: the AP did not like our MIC = wrong passphrase */
            fail(d, d->state == WIFI_HANDSHAKE && d->wpa.m1_count ? WIFI_ERR_WRONG_KEY : WIFI_ERR_DEAUTH, reason);
        }
        break;
    }
}

/* ---- receive: data ---------------------------------------------------------------------- */
static void install_keys(wifi_dev *d)
{
    wpa_sm *s = &d->wpa;
    NET_LOCK();
    if (s->install_ptk) {
        memset(&d->ptk, 0, sizeof d->ptk);
        memcpy(d->ptk.raw, s->ptk.tk, 16);
        aes_setkey(&d->ptk.aes, s->ptk.tk, 16);
        d->ptk.valid = 1;
        s->install_ptk = 0;
        if (d->ops->set_key && d->ops->set_key(d, 1, 0, s->ptk.tk, 16, NULL) == 1) d->ptk.hw = 1;
    }
    if (s->install_gtk) {
        wifi_key *k = &d->gtk[s->gtk_idx & 3];
        u64 rsc = 0;
        for (int i = 0; i < 6; i++) rsc |= (u64)s->gtk_rsc[i] << (8 * i);
        memset(k, 0, sizeof *k);
        memcpy(k->raw, s->gtk, 16);
        aes_setkey(&k->aes, s->gtk, 16);
        k->keyid = (u8)s->gtk_idx;
        for (int i = 0; i < WPA_REPLAY_TIDS; i++) k->rx_pn[i] = rsc;
        k->valid = 1;
        s->install_gtk = 0;
        if (d->ops->set_key && d->ops->set_key(d, 0, s->gtk_idx, s->gtk, 16, s->gtk_rsc) == 1) k->hw = 1;
    }
    if (s->install_igtk) {
        wifi_key *k = &d->igtk[s->igtk_idx & 1];
        memset(k, 0, sizeof *k);
        aes_setkey(&k->aes, s->igtk, 16);
        k->keyid = (u8)s->igtk_idx;
        for (int i = 0; i < 6; i++) k->rx_pn[0] |= (u64)s->igtk_ipn[i] << (8 * i);
        k->valid = 1;
        s->install_igtk = 0;
    }
    d->keys_installed = d->ptk.valid;
    NET_UNLOCK();
}

static void rx_eapol(wifi_dev *d, const u8 *eth, int len)
{
    u8 out[14 + 300];
    if (d->state < WIFI_HANDSHAKE || !d->akm) return;
    int was_done = d->wpa.state == WPA_DONE;
    int n = wpa_rx_eapol(&d->wpa, eth + 14, len - 14, out + 14, sizeof out - 14);
    if (n < 0) {
        WDBG("EAPOL-Key frame dropped: %s\n", wpa_last_error());
        if (d->wpa.state == WPA_FAILED) { local_disconnect(d, 17); fail(d, WIFI_ERR_UNSUPPORTED, 17); }
        return;
    }
    if (n > 0) {
        memcpy(out, d->bss.bssid, 6); memcpy(out + 6, d->mac, 6); out[12] = 0x88; out[13] = 0x8E;
        wifi_send_eth(d, out, 14 + n, 1);                     /* message 4 still goes out unencrypted: the key is installed after */
    }
    install_keys(d);
    if (d->wpa.state == WPA_DONE && !was_done && d->state == WIFI_HANDSHAKE) handshake_done(d);
    else if (was_done) WDBG("group key handshake: new GTK (key id %d)\n", d->wpa.gtk_idx);
}

static void handshake_done(wifi_dev *d) { link_up(d); }

static void deliver_eth(void *ctx, const u8 *eth, int len)
{
    wifi_dev *d = ctx;
    if (len < 14) return;
    if (eth[12] == 0x88 && eth[13] == 0x8E) {
        if (!memcmp(eth, d->mac, 6)) rx_eapol(d, eth, len);
        return;
    }
    if (d->state != WIFI_CONNECTED) return;
    if (!memcmp(eth + 6, d->mac, 6)) return;                  /* our own broadcast, sent back by the AP */
    d->rx_data++;
    if (d->nif) { NET_LOCK(); d->nif->rx_packets++; net_input(d->nif, eth, len); NET_UNLOCK(); }
}

static void rx_data(wifi_dev *d, u8 *f, int len, const wifi_rxinfo *ri)
{
    u16 fc = le16(f);
    if (d->state < WIFI_HANDSHAKE) return;
    if ((fc & (FC_TODS | FC_FROMDS)) != FC_FROMDS || memcmp(f + 10, d->bss.bssid, 6)) return;
    int group = f[4] & 1;
    if (!group && memcmp(f + 4, d->mac, 6)) return;
    d->last_rx = ng_now_ms();
    if (fc & 0x0040) return;                                  /* null / QoS null: no body */
    int hdrlen = wifi_hdrlen(f, len);
    if (hdrlen < 0) return;
    int qos = (fc & 0x0080) != 0, tid = qos ? f[24] & 15 : 16, amsdu = qos && (f[24] & 0x80);
    if ((fc & FC_MOREFRAG) || (f[22] & 0x0F)) { d->rx_dropped++; return; }    /* fragments: not reassembled */
    u16 seq = le16(f + 22) >> 4;
    int ba = !group && qos && tid < 8 && d->ba[tid].active;  /* in a block ack session the reordering buffer finds duplicates */
    int have_pn = 0;
    u64 pn = 0;
    if (!group && !ba) {
        if ((fc & FC_RETRY) && d->last_seq_valid[tid] && d->last_seq[tid] == seq) return;   /* duplicate */
        d->last_seq[tid] = seq; d->last_seq_valid[tid] = 1;
    }
    if (fc & FC_PROTECTED) {
        if (len < hdrlen + 16 && ri->decrypted != 1) return;
        wifi_key *k = group ? &d->gtk[(f[hdrlen + 3] >> 6) & 3] : &d->ptk;
        if (ri->decrypted == 1) goto plain;
        if (!k->valid) { d->rx_decrypt_fail++; return; }
        if (ri->decrypted == 2) {                             /* the device checked it; header and MIC are still there */
            const u8 *h = f + hdrlen;
            pn = (u64)h[0] | (u64)h[1] << 8 | (u64)h[4] << 16 | (u64)h[5] << 24 | (u64)h[6] << 32 | (u64)h[7] << 40;
            memmove(f + hdrlen, f + hdrlen + 8, (size_t)(len - hdrlen - 16));
            len -= 16;
        } else {
            len = ccmp_decrypt(&k->aes, f, len, hdrlen, &pn);
            if (len < 0) { d->rx_decrypt_fail++; return; }
        }
        have_pn = 1;
        if (group) pn |= (u64)(k - d->gtk) << 62;             /* which group key (a packet number has 48 bits): rx_deliver's replay check */
    } else if (d->akm) {
        /* plaintext on a protected network: only the EAPOL frames of the first handshake */
        if (d->keys_installed || group || amsdu) { d->rx_dropped++; return; }
        if (len < hdrlen + 8 || f[hdrlen + 6] != 0x88 || f[hdrlen + 7] != 0x8E) { d->rx_dropped++; return; }
    }
plain:
    if (ba) ba_input(d, tid, seq, f, len, hdrlen, have_pn, pn);
    else rx_deliver(d, f, len, hdrlen, have_pn, pn);
}

/* A decrypted data frame, in its final order: the replay check, then up to the network stack. */
static void rx_deliver(wifi_dev *d, u8 *f, int len, int hdrlen, int have_pn, u64 pn)
{
    u16 fc = le16(f);
    int group = f[4] & 1, qos = (fc & 0x0080) != 0, amsdu = qos && (f[24] & 0x80);
    if (have_pn) {
        wifi_key *k = &d->ptk;
        if (group) { k = &d->gtk[pn >> 62]; pn &= ~(3ull << 62); }
        int rt = qos ? f[24] & 15 : 0;
        if (!k || !k->valid) { d->rx_decrypt_fail++; return; }
        if (pn <= k->rx_pn[rt]) { d->rx_replay++; return; }
        k->rx_pn[rt] = pn;
    }
    if (amsdu) {
        d->rx_amsdu++;
        if (wifi_amsdu_split(f + hdrlen, len - hdrlen, d->mac, d->bss.bssid, deliver_eth, d) < 0) d->rx_dropped++;
    } else {
        static u8 eth[WIFI_FRAME_MAX];                        /* wifi thread only */
        int n = wifi_msdu_to_eth(eth, sizeof eth, f + 4, f + 16, f + hdrlen, len - hdrlen);
        if (n > 0) deliver_eth(d, eth, n);
    }
}

/* Host tests under AddressSanitizer: the frame is handled in a heap block of
 * exactly its size instead of our static buffer, so reading one byte past a
 * (hostile, short) frame is reported. (Poisoning the buffer's tail is not
 * enough: the compiler does not check accesses to a global at constant
 * offsets.) */
#if defined(NET_HOST) && defined(__SANITIZE_ADDRESS__)
#define RX_EXACT 1
#endif

void wifi_rx(wifi_dev *d, const u8 *frame, int len, const wifi_rxinfo *ri)
{
#ifdef RX_EXACT
    if (len < 16 || len > 4096) return;
    u8 *buf = malloc((size_t)len);
#else
    static u8 buf[4096];                                      /* wifi thread only; never re-entered */
    if (len < 16 || len > (int)sizeof buf) return;
#endif
    memcpy(buf, frame, (size_t)len);                          /* decrypted in place */
    u16 fc = le16(buf);
    if ((fc & 3) != 0) goto out;                              /* protocol version */
    if ((fc & FC_TYPE_MASK) == FC_TYPE_CTL) { if (FC_KIND(fc) == FC_BAR) rx_bar(d, buf, len); goto out; }
    if (len < 24) goto out;
    if ((fc & FC_TYPE_MASK) == FC_TYPE_MGMT) rx_mgmt(d, buf, len, ri);
    else if ((fc & FC_TYPE_MASK) == FC_TYPE_DATA) rx_data(d, buf, len, ri);
out:;
#ifdef RX_EXACT
    free(buf);
#endif
}

void wifi_beacon_loss(wifi_dev *d, int missed)
{
    if (d->state == WIFI_CONNECTED && missed >= 20) fail(d, WIFI_ERR_BEACON_LOSS, 0);
}

/* ---- requests from other threads ----------------------------------------------------------- */
int wifi_request_scan(wifi_dev *d) { NET_LOCK(); d->req_scan = 1; NET_UNLOCK(); return 0; }
int wifi_request_disconnect(wifi_dev *d) { NET_LOCK(); d->req_disconnect = 1; d->req_connect = 0; NET_UNLOCK(); return 0; }
int wifi_request_connect(wifi_dev *d, const wifi_profile *p)
{
    NET_LOCK();
    d->req_prof = *p; d->req_connect = 1; d->req_disconnect = 0;
    NET_UNLOCK();
    return 0;
}

void wifi_make_profile(wifi_profile *p, const char *ssid, const char *pass)
{
    memset(p, 0, sizeof *p);
    size_t n = strlen(ssid);
    if (n > WIFI_SSID_MAX) n = WIFI_SSID_MAX;
    memcpy(p->ssid, ssid, n); p->ssid_len = (u8)n;
    p->auto_connect = 1;
    p->sec = WIFI_SEC_OPEN;
    if (pass && pass[0]) {
        size_t pl = strlen(pass);
        p->sec = 0xFF;                                        /* WPA2 or WPA3: whatever the network offers */
        if (pl == 64) {                                       /* 64 hex digits: the PMK itself */
            int ok = 1;
            for (int i = 0; i < 32; i++) {
                int v = 0;
                for (int j = 0; j < 2; j++) {
                    char c = pass[2 * i + j];
                    int x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                    if (x < 0) ok = 0;
                    v = v << 4 | (x & 15);
                }
                p->pmk[i] = (u8)v;
            }
            p->have_pmk = (u8)ok;
        } else if (pl >= 8 && pl < 64) {
            wpa_psk_to_pmk(pass, p->ssid, p->ssid_len, p->pmk);
            p->have_pmk = 1;
            memcpy(p->password, pass, pl + 1);
        }
    }
}

void wifi_set_power_save(wifi_dev *d, int on)
{
    d->ps_wanted = on;
    if (d->state != WIFI_CONNECTED) return;
    if (d->ops->set_power_save && d->ops->set_power_save(d, on) == 1) { d->ps_on = on ? 2 : 0; return; }   /* the device does it */
    d->ps_on = on ? 1 : 0;
    if (!on && d->ps_dozing) { send_null(d, 0); d->ps_dozing = 0; }
    d->ps_idle_since = ng_now_ms();
}

/* ---- the state machine's clock --------------------------------------------------------------- */
static void roam_check(wifi_dev *d, u64 now)
{
    if (!d->ops->scan) return;                                /* a soft scan would leave the channel */
    if (d->roam_pending) {
        if (d->scanning) return;
        d->roam_pending = 0;
        /* the roam scan has finished: is another AP of this network clearly better? */
        wifi_bss *b = wifi_bss_best(d, d->bss.ssid, d->bss.ssid_len, NULL, d->bss.bssid);
        if (b && now - b->last_seen < 10000 && b->rssi >= d->rssi_avg + ROAM_MARGIN && b->sec == d->bss.sec) {
            char m[18];
            wifi_bss nb = *b;
            u8 prev[6];
            WLOG("roaming to %s (%d dBm, was %d dBm)\n", mac_str(nb.bssid, m), nb.rssi, d->rssi_avg);
            memcpy(prev, d->bss.bssid, 6);
            local_disconnect(d, 3);
            link_down(d, 1);                                  /* keep the IP address */
            if (d->ops->leave) d->ops->leave(d);
            d->roams++;
            start_join(d, &nb);
            if (d->state >= WIFI_JOINING) { d->reassoc = 1; memcpy(d->prev_bssid, prev, 6); }
        }
        return;
    }
    if (d->rssi_avg >= ROAM_RSSI) { d->low_rssi_since = 0; return; }
    if (!d->low_rssi_since) d->low_rssi_since = now;
    if (now - d->low_rssi_since < 3000 || d->scanning) return;
    if (d->last_roam_scan && now - d->last_roam_scan < 30000) return;
    d->last_roam_scan = now;
    if (start_scan(d, d->bss.ssid, d->bss.ssid_len, 1) == 0) d->roam_pending = 1;
}

void wifi_run(wifi_dev *d)
{
    if (d->ops->service) d->ops->service(d);
    u64 now = ng_now_ms();

    /* requests */
    int rs, rc, rd; wifi_profile p;
    NET_LOCK();
    rs = d->req_scan; rc = d->req_connect; rd = d->req_disconnect;
    d->req_scan = d->req_connect = d->req_disconnect = 0;
    if (rc) p = d->req_prof;
    NET_UNLOCK();
    if (rd || rc) {
        if (d->state >= WIFI_JOINING) { local_disconnect(d, 3); fail(d, WIFI_ERR_USER, 3); }
        else set_state(d, WIFI_DISCONNECTED);
        d->have_prof = 0; d->reconnect_at = 0; d->last_error = rd ? WIFI_ERR_USER : WIFI_OK;
    }
    if (rc) {
        d->prof = p; d->have_prof = 1; d->reconnect_tries = 0;
        begin_connect(d);
    }
    if (rs && !d->scanning && d->state != WIFI_JOINING) start_scan(d, NULL, 0, 0);

    now = ng_now_ms();                                        /* the calls above may have taken time (and set time stamps) */
    if (d->scanning) {
        if (!d->ops->scan) soft_scan_step(d, now);
        else if (now > d->scan_started && now - d->scan_started > SCAN_TIMEOUT_MS) { WLOG("scan timed out\n"); wifi_scan_done(d); }
    }

    switch (d->state) {
    case WIFI_DISCONNECTED:
        if (d->have_prof && d->reconnect_at && now >= d->reconnect_at) begin_connect(d);
        break;
    case WIFI_SCANNING:
        if (!d->scanning) {
            wifi_bss *b = wifi_bss_best(d, d->prof.ssid, d->prof.ssid_len, d->prof.have_bssid ? d->prof.bssid : NULL, NULL);
            if (b && now - b->last_seen < 20000) start_join(d, b);
            else if (++d->tries < 3) { if (start_scan(d, d->prof.ssid, d->prof.ssid_len, 1) < 0) fail(d, WIFI_ERR_DRIVER, 0); }
            else fail(d, WIFI_ERR_NOT_FOUND, 0);
        }
        break;
    case WIFI_AUTHENTICATING:
        if (now >= d->timer_at) {
            /* SAE: an AP that cannot verify our confirm just stays silent - that is what a wrong password looks like */
            if (++d->tries >= AUTH_TRIES) fail(d, d->akm == AKM_SAE && d->auth_trans == 2 ? WIFI_ERR_WRONG_KEY : WIFI_ERR_AUTH_TIMEOUT, 0);
            else send_auth(d);
        }
        break;
    case WIFI_ASSOCIATING:
        if (now >= d->timer_at) { if (++d->tries >= AUTH_TRIES) { local_disconnect(d, 3); fail(d, WIFI_ERR_ASSOC_TIMEOUT, 0); } else send_assoc(d); }
        break;
    case WIFI_HANDSHAKE:
        if (now >= d->timer_at) { local_disconnect(d, 15); fail(d, WIFI_ERR_HANDSHAKE_TIMEOUT, 15); }
        break;
    case WIFI_CONNECTED:
        if (now - d->last_beacon > BEACON_LOSS_MS && now - d->last_rx > BEACON_LOSS_MS) { fail(d, WIFI_ERR_BEACON_LOSS, 0); break; }
        ba_timer(d, now);
        if (d->state != WIFI_CONNECTED) break;
        roam_check(d, now);
        if (d->state == WIFI_CONNECTED && d->ps_on == 1 && !d->ps_dozing && now - d->ps_idle_since > 200 && now - d->last_rx > 200) {
            send_null(d, 1);                                  /* "going to sleep": the AP buffers our frames until we ask */
            d->ps_dozing = 1;
        }
        break;
    }
}

int wifi_attach(wifi_dev *d)
{
    netif *n = kmalloc(sizeof *n);
    if (!n) return -1;
    memset(n, 0, sizeof *n);
    strcpy(n->name, "wlan0");
    n->driver = d->name;
    memcpy(n->mac, d->mac, 6);
    n->mtu = 1500;
    n->tx = nif_tx;
    n->drv = d;
    d->nif = n;
    d->auto_reconnect = 1;
    d->state = WIFI_DISCONNECTED;
    wifi_regulatory_apply(&d->caps);
    NET_LOCK();
    net_add_if(n);
    NET_UNLOCK();
    if (!primary) primary = d;
    return 0;
}
