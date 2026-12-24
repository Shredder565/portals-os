/*
 * scan.c - the table of networks (BSSs) seen in beacons and probe responses.
 */
#include "ieee80211.h"

wifi_bss *wifi_bss_find(wifi_dev *d, const u8 *bssid)
{
    for (int i = 0; i < d->n_bss; i++) if (!memcmp(d->bss_table[i].bssid, bssid, 6)) return &d->bss_table[i];
    return NULL;
}

/* Add or refresh an entry. A beacon with a hidden SSID does not erase the
 * name a probe response gave us. When the table is full the entry seen
 * longest ago goes. */
wifi_bss *wifi_bss_update(wifi_dev *d, const wifi_bss *b)
{
    wifi_bss *e = wifi_bss_find(d, b->bssid);
    if (e) {
        u8 ssid[WIFI_SSID_MAX + 1], sl = e->ssid_len, fp = e->from_probe;
        memcpy(ssid, e->ssid, sizeof ssid);
        int rssi = e->rssi;
        *e = *b;
        if (!b->ssid_len && sl) { memcpy(e->ssid, ssid, sizeof ssid); e->ssid_len = sl; e->from_probe = fp; }
        if (rssi && b->rssi) e->rssi = (s8)((rssi * 3 + b->rssi) / 4);      /* smooth */
        return e;
    }
    if (d->n_bss < WIFI_BSS_MAX) e = &d->bss_table[d->n_bss++];
    else {
        e = &d->bss_table[0];
        for (int i = 1; i < d->n_bss; i++) if (d->bss_table[i].last_seen < e->last_seen) e = &d->bss_table[i];
    }
    *e = *b;
    return e;
}

void wifi_bss_expire(wifi_dev *d, u64 now, u64 max_age)
{
    for (int i = 0; i < d->n_bss; ) {
        wifi_bss *e = &d->bss_table[i];
        int current = d->state >= WIFI_JOINING && !memcmp(e->bssid, d->bss.bssid, 6);
        if (!current && now - e->last_seen > max_age) *e = d->bss_table[--d->n_bss];
        else i++;
    }
}

/* The strongest BSS of a network (optionally one BSSID, optionally not one). */
wifi_bss *wifi_bss_best(wifi_dev *d, const u8 *ssid, int ssid_len, const u8 *bssid, const u8 *not_bssid)
{
    wifi_bss *best = NULL;
    for (int i = 0; i < d->n_bss; i++) {
        wifi_bss *e = &d->bss_table[i];
        if (e->ssid_len != ssid_len || memcmp(e->ssid, ssid, (size_t)ssid_len)) continue;
        if (bssid && memcmp(e->bssid, bssid, 6)) continue;
        if (not_bssid && !memcmp(e->bssid, not_bssid, 6)) continue;
        if (!(e->capab & CAP_ESS)) continue;
        if (!best || e->rssi > best->rssi) best = e;
    }
    return best;
}

int wifi_get_bss_list(wifi_dev *d, wifi_bss *out, int max)
{
    NET_LOCK();
    int n = d->n_bss < max ? d->n_bss : max;
    memcpy(out, d->bss_table, (size_t)n * sizeof *out);
    NET_UNLOCK();
    /* strongest first */
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && out[j].rssi > out[j - 1].rssi; j--) { wifi_bss t = out[j]; out[j] = out[j - 1]; out[j - 1] = t; }
    return n;
}

int wifi_signal_percent(int rssi)          /* like Windows: -100 dBm = 0 %, -50 dBm = 100 % */
{
    if (rssi <= -100) return 0;
    if (rssi >= -50) return 100;
    return 2 * (rssi + 100);
}

/* ---- regulatory: the world-safe channel set (ieee80211.h) ----------------------------------- */
int wifi_regulatory_flags(int chan, int band)
{
    if (band == 0) return chan >= 1 && chan <= 11 ? 0 : chan == 12 || chan == 13 ? WIFI_CHAN_PASSIVE : -1;
    if (band == 1) {
        if (chan >= 36 && chan <= 48 && chan % 4 == 0) return WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT;
        if (chan >= 52 && chan <= 144 && chan % 4 == 0 && (chan <= 64 || chan >= 100)) return WIFI_CHAN_PASSIVE | WIFI_CHAN_DFS;
        if (chan >= 149 && chan <= 165 && chan % 4 == 1) return WIFI_CHAN_PASSIVE | WIFI_CHAN_HINT;
        return -1;
    }
    if (band == 2) return chan >= 1 && chan <= 233 ? WIFI_CHAN_PASSIVE : -1;
    return -1;
}

void wifi_regulatory_apply(wifi_caps *c)
{
    int n = 0;
    for (int i = 0; i < c->n_chans && i < WIFI_MAX_CHANNELS; i++) {
        int f = wifi_regulatory_flags(c->chans[i].chan, c->chans[i].band);
        if (f < 0) continue;
        c->chans[n] = c->chans[i];
        c->chans[n].flags = (u8)(f | (c->chans[i].flags & (WIFI_CHAN_PASSIVE | WIFI_CHAN_DFS)));
        if (c->chans[i].flags & WIFI_CHAN_PASSIVE) c->chans[n].flags &= (u8)~WIFI_CHAN_HINT;   /* the device said passive: stays passive */
        n++;
    }
    c->n_chans = n;
}

/* May we send probe requests on this channel now? (a "beacon hint": an access point heard there in the last minute) */
int wifi_chan_active_now(wifi_dev *d, const wifi_chan *c, u64 now)
{
    if (!(c->flags & WIFI_CHAN_PASSIVE)) return 1;
    if (!(c->flags & WIFI_CHAN_HINT) || (c->flags & WIFI_CHAN_DFS)) return 0;
    for (int i = 0; i < d->n_bss; i++)
        if (d->bss_table[i].channel == c->chan && d->bss_table[i].band == c->band && now - d->bss_table[i].last_seen < 60000) return 1;
    return 0;
}
