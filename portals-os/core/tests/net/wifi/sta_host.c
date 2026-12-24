/*
 * sta_host.c - the station under test, as a process the test script drives.
 *
 * It holds the real code: the 802.11 stack (core/net/wifi), the TCP/IP
 * stack (core/net) and a Wi-Fi device - "fake" (fakedrv.c) or the Intel
 * driver (core/drivers/net/wifi/iwl) on a simulated card (iwlsim.c). The
 * radio is the pipe to simap.py, in lock step:
 *
 *   station -> script   one line per event, then "t <ms>" once per simulated ms
 *       tx <hex>                   a frame on the air
 *       scan <passive> <probe hex> a scan started (the script answers with rx.., scandone)
 *       res <text>                 the answer to a command
 *       anything else              log text
 *   script -> station   after every "t": any number of lines, then "."
 *       rx <chan> <rssi> <hex>     a frame from an AP
 *       scandone
 *       cmd <command>              connect/disconnect/scan/status/list/ping/ps/stats/quit
 */
#include <stdarg.h>
#include <unistd.h>
#include "air.h"

extern u64 host_now;
extern void (*host_pump)(void);
extern int wifi_host_fixed_random, fakedrv_soft_scan;
void (*air_rx)(const u8 *frame, int len, int chan, int rssi);
void (*air_scan_done)(void);
int air_channel;
static wifi_dev *dev;
static int use_iwl, quit;
static char pending_cmd[600];

static void hexout(const u8 *p, int n) { for (int i = 0; i < n; i++) printf("%02x", p[i]); }
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static int unhex(const char *s, u8 *out, int max)
{
    int n = 0;
    for (; hexval(s[0]) >= 0 && hexval(s[1]) >= 0 && n < max; s += 2) out[n++] = (u8)(hexval(s[0]) << 4 | hexval(s[1]));
    return n;
}

void air_tx(const u8 *f, int len) { printf("tx "); hexout(f, len); printf("\n"); }
void air_scan(const wifi_scan_req *req, const u8 *probe, int n) { printf("scan %d ", req->passive); if (n) hexout(probe, n); else printf("-"); printf("\n"); }
void air_event(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("ev "); vprintf(fmt, ap); printf("\n"); va_end(ap); }

/* one simulated millisecond */
static void pump(void)
{
    static char line[12000];
    static u8 frame[5000];
    static int depth;
    host_now++;
    if (depth++ == 0 && dev) {
        if (use_iwl) iwlsim_step();
        wifi_run(dev);
        net_poll();
    } else if (use_iwl) iwlsim_step();                       /* nested (a blocking driver call or ping): keep the device alive */
    printf("t %llu\n", (unsigned long long)host_now);
    fflush(stdout);
    while (fgets(line, sizeof line, stdin)) {
        if (line[0] == '.') break;
        if (!strncmp(line, "rx ", 3)) {
            int chan, rssi, off = 0;
            if (sscanf(line + 3, "%d %d %n", &chan, &rssi, &off) >= 2 && air_rx) {
                int n = unhex(line + 3 + off, frame, sizeof frame);
                air_rx(frame, n, chan, rssi);
            }
        } else if (!strncmp(line, "scandone", 8)) { if (air_scan_done) air_scan_done(); }
        else if (!strncmp(line, "cmd ", 4)) { strncpy(pending_cmd, line + 4, sizeof pending_cmd - 1); pending_cmd[strcspn(pending_cmd, "\n")] = 0; }
    }
    if (feof(stdin)) exit(0);
    depth--;
}

static void run_cmd(char *c)
{
    char a1[200] = "", a2[300] = "";
    u8 b1[100], b2[200];
    if (!strncmp(c, "connect ", 8)) {
        wifi_profile p;
        sscanf(c + 8, "%199s %299s", a1, a2);
        int n1 = unhex(a1, b1, 32), n2 = a2[0] == '-' ? 0 : unhex(a2, b2, 100);
        b1[n1] = 0; b2[n2] = 0;
        wifi_make_profile(&p, (char *)b1, n2 ? (char *)b2 : NULL);
        wifi_request_connect(dev, &p);
        printf("res ok\n");
    } else if (!strcmp(c, "disconnect")) { wifi_request_disconnect(dev); printf("res ok\n"); }
    else if (!strcmp(c, "scan")) { wifi_request_scan(dev); printf("res ok\n"); }
    else if (!strcmp(c, "status")) {
        char ip[16];
        printf("res state=%d err=%d reason=%d status=%d ip=%s bssid=%02x:%02x:%02x:%02x:%02x:%02x akm=%d mfp=%d rssi=%d scanseq=%d scanning=%d dozing=%d retry=%d\n",
               dev->state, dev->last_error, dev->last_reason, dev->last_status, ip_str(dev->nif->ip, ip),
               dev->bss.bssid[0], dev->bss.bssid[1], dev->bss.bssid[2], dev->bss.bssid[3], dev->bss.bssid[4], dev->bss.bssid[5],
               dev->akm, dev->mfp, dev->rssi_avg, dev->scan_seq, dev->scanning, dev->ps_dozing, dev->reconnect_at != 0);
    } else if (!strcmp(c, "stats")) {
        printf("res rx_data=%u tx_data=%u decrypt_fail=%u replay=%u dropped=%u amsdu=%u roams=%u reconnects=%d rekeys=%d m1=%d m3=%d tx_pn=%llu reordered=%u ba_dup=%u ba_timeout=%u ba_sessions=%u ba_stored=%d\n",
               dev->rx_data, dev->tx_data, dev->rx_decrypt_fail, dev->rx_replay, dev->rx_dropped, dev->rx_amsdu, dev->roams, dev->reconnects,
               dev->wpa.group_rekeys, dev->wpa.m1_count, dev->wpa.m3_count, (unsigned long long)dev->ptk.tx_pn,
               dev->rx_reordered, dev->rx_ba_dup, dev->rx_ba_timeout, dev->ba_sessions, dev->ba[0].stored);
    } else if (!strcmp(c, "list")) {
        static wifi_bss l[WIFI_BSS_MAX];
        int n = wifi_get_bss_list(dev, l, WIFI_BSS_MAX);
        printf("res %d", n);
        for (int i = 0; i < n; i++) {
            printf(" ");
            hexout(l[i].ssid, l[i].ssid_len);
            printf(",%d,%d,%d,%d,%x,%d%d%d", l[i].channel, l[i].rssi, l[i].sec, l[i].mfpc + l[i].mfpr, l[i].akms, l[i].ht, l[i].vht, l[i].he);
        }
        printf("\n");
    } else if (!strncmp(c, "ping ", 5)) {
        u32 ip = 0;
        ip_parse(c + 5, &ip);
        int ms = net_ping(ip, 56, 1500);
        printf("res ping %d\n", ms);
    } else if (!strncmp(c, "tcp ", 4)) {
        /* tcp <ip> <port> <bytes>: send a pattern to an echo server, read it back and compare */
        char ips[40]; int port = 0, total = 0, sent = 0, got = 0, bad = 0;
        u32 ip = 0;
        sscanf(c + 4, "%39s %d %d", ips, &port, &total);
        ip_parse(ips, &ip);
        tcp_pcb *t = tcp_new();
        u64 start = host_now, end = host_now + 120000;
        if (getenv("TCP_MS")) end = host_now + (u64)atoi(getenv("TCP_MS"));
        int r = t ? tcp_connect(t, ip, (u16)port) : -1;
        while (r >= 0 && got < total && host_now < end) {
            u8 buf[1400];
            if (sent < total && tcp_writable(t)) {
                int n = total - sent < (int)sizeof buf ? total - sent : (int)sizeof buf;
                for (int i = 0; i < n; i++) buf[i] = (u8)((sent + i) * 7 + ((sent + i) >> 8) + 3);
                n = tcp_write(t, buf, n);
                if (n > 0) sent += n;
            }
            int n = tcp_read(t, buf, sizeof buf);
            if (n == 0 || t->err) { printf("tcp: connection ended (state %s, error %d, %d retries, rto %u ms)\n", tcp_state_names[t->state], t->err, t->retries, t->rto); break; }
            for (int i = 0; i < n; i++) if (buf[i] != (u8)((got + i) * 7 + ((got + i) >> 8) + 3)) bad++;
            if (n > 0) got += n;
            ng_wait();
        }
        if (t && got != total) printf("tcp: stuck in state %s: snd_una +%u, snd_nxt +%u, rcv_nxt +%u, rto %u ms, %d retries, cwnd %u, peer window %u; wifi state %d, %u replays\n", tcp_state_names[t->state],
                                      t->snd_una - t->iss, t->snd_nxt - t->iss, t->rcv_nxt - t->irs, t->rto, t->retries, t->cwnd, t->snd_wnd, dev->state, dev->rx_replay);
        if (t) tcp_close(t);
        printf("res tcp %s sent=%d echoed=%d bad=%d ms=%llu\n", r >= 0 && got == total && !bad ? "ok" : "FAILED", sent, got, bad, (unsigned long long)(host_now - start));
    } else if (!strncmp(c, "ps ", 3)) { wifi_set_power_save(dev, c[3] == '1'); dev->ps_idle_since = host_now; printf("res ok\n"); }
    else if (!strncmp(c, "verbose ", 8)) { wifi_verbose = c[8] == '1'; printf("res ok\n"); }
    else if (!strcmp(c, "dump")) { if (dev->ops->dump) dev->ops->dump(dev); printf("res ok\n"); }
    else if (!strncmp(c, "sim ", 4)) { if (use_iwl) iwlsim_command(c + 4); printf("res ok\n"); }
    else if (!strcmp(c, "simerr")) printf("res %d\n", use_iwl ? sim_errors() : 0);
    else if (!strcmp(c, "quit")) { quit = 1; printf("res bye\n"); }
    else printf("res unknown command\n");
}

int main(int argc, char **argv)
{
    const char *driver = "fake";
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--driver") && i + 1 < argc) driver = argv[++i];
        else if (!strcmp(argv[i], "--soft-scan")) fakedrv_soft_scan = 1;
        else if (!strcmp(argv[i], "--fixed-random")) wifi_host_fixed_random = 1;
        else if (!strcmp(argv[i], "--verbose")) wifi_verbose = 1;
    }
    net_init();
    net_local_shortcut = 0;
    host_pump = pump;
    if (!strcmp(driver, "fake")) dev = fakedrv_create();
    else { use_iwl = 1; dev = iwlsim_create(driver); }
    if (!dev) { printf("res no device\n"); fflush(stdout); return 1; }
    printf("ev ready %02x%02x%02x%02x%02x%02x %s\n", dev->mac[0], dev->mac[1], dev->mac[2], dev->mac[3], dev->mac[4], dev->mac[5], dev->name);
    while (!quit) {
        pump();
        if (pending_cmd[0]) { char c[600]; strcpy(c, pending_cmd); pending_cmd[0] = 0; run_cmd(c); }
    }
    fflush(stdout);
    return 0;
}
