/*
 * fakedrv.c - the simplest possible Wi-Fi "device" for the host tests: a
 * driver whose radio is the test's pipe (air.h). No firmware, no registers:
 * it exercises the 802.11 stack alone. With soft_scan the stack scans by
 * itself (set_channel + probe requests) instead of asking the "firmware".
 */
#include "air.h"

static wifi_dev dev;
int fakedrv_soft_scan;
static int scanning;

static void rx(const u8 *f, int len, int chan, int rssi)
{
    wifi_rxinfo ri = { (s8)rssi, (u8)chan, (u8)(chan > 14), 0, 0 };
    if (air_channel && chan != air_channel && !scanning) return;       /* tuned elsewhere */
    wifi_rx(&dev, f, len, &ri);
}
static void scan_done(void) { scanning = 0; wifi_scan_done(&dev); }

static int op_scan(wifi_dev *d, const wifi_scan_req *req)
{
    u8 probe[200];
    int n = 0;
    if (!req->passive)
        n = wifi_build_probe_req(probe, d->mac, req->ssids[0].ssid, req->n_ssids ? req->ssids[0].len : 0, 0, 0, NULL);
    scanning = 1;
    air_scan(req, probe, n);
    return 0;
}
static int op_set_channel(wifi_dev *d, int chan, int band) { (void)d; (void)band; air_channel = chan; air_event("chan %d", chan); return 0; }
static int op_join(wifi_dev *d, const wifi_bss *b)
{
    (void)d;
    air_channel = b->channel;
    air_event("join %d %02x:%02x:%02x:%02x:%02x:%02x", b->channel, b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5]);
    return 0;
}
static int op_set_assoc(wifi_dev *d, const wifi_bss *b, int assoc, u16 aid) { (void)d; (void)b; air_event("assoc %d %d", assoc, aid); return 0; }
static int op_leave(wifi_dev *d) { (void)d; air_event("leave"); return 0; }
static int op_tx(wifi_dev *d, const u8 *f, int len, u32 flags) { (void)d; (void)flags; air_tx(f, len); return 0; }

static int op_ampdu_rx(wifi_dev *d, int tid, int start, u16 ssn, int size) { (void)d; air_event("ba %d %d %d %d", tid, start, ssn, size); return 0; }

static wifi_ops ops = { op_scan, op_set_channel, op_join, op_set_assoc, op_leave, op_tx, NULL, NULL, NULL, NULL, op_ampdu_rx };

wifi_dev *fakedrv_create(void)
{
    static const u8 mac[6] = { 0x02, 0x50, 0x4F, 0x52, 0x54, 0x01 };
    memset(&dev, 0, sizeof dev);
    if (fakedrv_soft_scan) ops.scan = NULL;
    dev.ops = &ops;
    dev.name = "fake Wi-Fi adapter";
    memcpy(dev.mac, mac, 6);
    dev.caps.bands = 3;
    dev.caps.ht = 1; dev.caps.ht_cap = 0x002C; dev.caps.ht_ampdu = 0x17;
    dev.caps.ht_mcs[0] = 0xFF; dev.caps.ht_mcs[1] = 0xFF;
    dev.caps.streams = 2;
    static const u8 ch[] = { 1, 6, 11, 13, 14, 36, 52, 100, 149 };
    for (unsigned i = 0; i < sizeof ch; i++) { dev.caps.chans[i].chan = ch[i]; dev.caps.chans[i].band = ch[i] > 14; }
    dev.caps.n_chans = sizeof ch;
    wifi_attach(&dev);
    air_rx = rx;
    air_scan_done = scan_done;
    return &dev;
}
