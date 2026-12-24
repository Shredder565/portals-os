/*
 * wifi_kernel.c - the Wi-Fi service of the kernel: what sits between the
 * 802.11 stack (core/net/wifi), a Wi-Fi driver and everything else.
 *
 *   - the "wifi" thread: brings the adapter up once C: is there (firmware
 *     files, registry), then runs the 802.11 state machine (wifi_run);
 *   - saved networks in the registry:
 *       HKLM\SOFTWARE\Portals\Wlan\Profiles\<ssid in hex>   SSID, Security, AutoConnect
 *       HKLM\SAM\Wlan\<ssid in hex>                         PMK, Password - both encrypted with the machine
 *                                                           key (HKLM\SAM\Wlan\MachineKey): obfuscation until
 *                                                           DPAPI exists, see "secrets at rest" below
 *     (the SAM hive is readable by SYSTEM only; no system call returns a key in the clear);
 *     a saved network in range is joined by itself;
 *   - status for user mode: system calls 0x1D40.. (wlan_abi.h, wlanapi.dll),
 *     the key HKLM\SOFTWARE\Portals\Wlan\Status (State, SSID, SignalBars, ...;
 *     rewritten only when something changes) and wifi_tray_status() for the
 *     desktop's tray;
 *   - the shell command "wifi".
 */
#include "../../../net/wifi/ieee80211.h"
#include "wlan_abi.h"
#include "wifi_kernel.h"

int cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
int cm_kdel(const char *path, const char *value);
int cm_kenum(const char *path, u32 i, int values, char *name, u32 max);
#define REG_SZ 1
#define REG_BINARY 3
#define REG_DWORD 4
#define PROFILES "MACHINE\\SOFTWARE\\Portals\\Wlan\\Profiles"
#define SECRETS  "MACHINE\\SAM\\Wlan"
#define STATUS   "MACHINE\\SOFTWARE\\Portals\\Wlan\\Status"
extern int wifi_ht_mode;

/* ---- random numbers (nonces, SAE secrets) ------------------------------------------------- */
static u8 rng_pool[32];
static spinlock_t rng_lock = SPINLOCK_INIT;
void tls_random(void *buf, size_t n)
{
    u8 *out = buf;
    while (n) {
        hash_state s;
        u64 v[6];
        u32 a, b, c, d;
        u8 h[32];
        __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
        v[0] = (u64)d << 32 | a; v[1] = filetime_now(); v[2] = tick_ms(); v[3] = v[4] = 0; v[5] = (u64)(uintptr_t)out;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        if ((c >> 30) & 1)
            for (int i = 0; i < 2; i++) { u64 r = 0; u8 ok = 0; __asm__ volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok)); if (ok) v[3 + i] = r; }
        u64 f = spin_lock_irqsave(&rng_lock);
        sha256_init(&s); sha256_update(&s, rng_pool, 32); sha256_update(&s, v, sizeof v); sha256_final(&s, h);
        memcpy(rng_pool, h, 32);
        sha256_init(&s); sha256_update(&s, h, 32); sha256_update(&s, "out", 3); sha256_final(&s, h);
        spin_unlock_irqrestore(&rng_lock, f);
        size_t k = n < 32 ? n : 32;
        memcpy(out, h, k);
        out += k; n -= k;
    }
}
void wifi_random(u8 *out, int n) { tls_random(out, (size_t)n); }

/* ---- the adapter and its thread ----------------------------------------------------------- */
static wifi_dev *(*adapter_start)(void *arg);
static void *adapter_arg;
static const char *adapter_desc = "";
static wifi_dev *dev;
static kevent_t wifi_ev;
static int thread_started, bringup_done, bringup_failed;
static u64 next_auto, last_status;
static int saved_for_current;

void wifi_kernel_wake(void) { if (thread_started) kevent_set(&wifi_ev); }

static void hexname(const u8 *ssid, int len, char *out)
{
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 0; i < len; i++) { out[2 * i] = hx[ssid[i] >> 4]; out[2 * i + 1] = hx[ssid[i] & 15]; }
    out[2 * len] = 0;
    if (!len) { out[0] = '_'; out[1] = 0; }
}
static int unhexname(const char *s, u8 *out)
{
    int n = 0;
    for (; s[0] && s[1] && n < 32; s += 2) {
        int a = s[0] <= '9' ? s[0] - '0' : (s[0] | 32) - 'a' + 10, b = s[1] <= '9' ? s[1] - '0' : (s[1] | 32) - 'a' + 10;
        if (a < 0 || a > 15 || b < 0 || b > 15) return 0;
        out[n++] = (u8)(a << 4 | b);
    }
    return n;
}
static void reg_sz(const char *path, const char *name, const char *text)
{
    wchar w[128];
    int n = 0;
    for (; text[n] && n < 126; n++) w[n] = (u8)text[n];
    w[n++] = 0;
    cm_kset(path, name, REG_SZ, w, (u32)n * 2);
}
static void reg_dw(const char *path, const char *name, u32 v) { cm_kset(path, name, REG_DWORD, &v, 4); }

/* ---- secrets at rest: "protected by a machine key" ----------------------------------------------
 * The passphrase and the PMK of a saved network are stored encrypted (AES-128-CCM, a random
 * nonce per value, the profile's registry name as associated data so a value cannot be moved
 * to another network) under a key derived from 32 random bytes made on first use:
 * HKLM\SAM\Wlan\MachineKey.
 * THIS IS OBFUSCATION, NOT PROTECTION: the machine key lies in the same hive as the values it
 * encrypts (the SAM hive, which only SYSTEM can open - that access rule is the real barrier
 * while the system runs; against somebody who reads the disk there is none). It keeps
 * passphrases out of registry dumps, exports and backups of single keys, and gives
 * WlanGetProfile something to return that is not the passphrase. When Portals gets DPAPI (a
 * key sealed by the logon secret or a TPM), this is the one place to change. */
#define PROT_OVERHEAD 25                                   /* "PWK1" + 13-byte nonce + 8-byte tag */
static int machine_key(aes_key *k)
{
    u8 mk[32], h[32];
    u32 type, size = sizeof mk;
    hash_state st;
    if (cm_kget(SECRETS, "MachineKey", &type, mk, &size) != 0 || size != 32) {
        tls_random(mk, 32);
        if (cm_kset(SECRETS, "MachineKey", REG_BINARY, mk, 32) != 0) return -1;
    }
    sha256_init(&st); sha256_update(&st, mk, 32); sha256_update(&st, "Portals Wlan profile key v1", 27); sha256_final(&st, h);
    aes_setkey(k, h, 16);
    tls_wipe(mk, sizeof mk); tls_wipe(h, sizeof h);
    return 0;
}
static int protect(const char *name, const void *data, int len, u8 *out)       /* -> blob length (len + 25) or -1 */
{
    aes_key k;
    if (len < 0 || len > 96 || machine_key(&k) < 0) return -1;
    memcpy(out, "PWK1", 4);
    tls_random(out + 4, 13);
    aes_ccm_seal(&k, out + 4, 13, (const u8 *)name, (int)strlen(name), data, len, out + 17, 8);
    tls_wipe(&k, sizeof k);
    return len + PROT_OVERHEAD;
}
static int unprotect(const char *name, const u8 *blob, int blen, void *out, int max)   /* -> plaintext length or -1 */
{
    aes_key k;
    if (blen < PROT_OVERHEAD || blen - PROT_OVERHEAD > max || memcmp(blob, "PWK1", 4) || machine_key(&k) < 0) return -1;
    int n = aes_ccm_open(&k, blob + 4, 13, (const u8 *)name, (int)strlen(name), blob + 17, blen - 17, out, 8);
    tls_wipe(&k, sizeof k);
    return n;
}

/* ---- saved networks -------------------------------------------------------------------------- */
static void profile_save(const wifi_profile *p, int sae_used)
{
    char path[160], hex[70];
    u8 blob[128];
    int n;
    hexname(p->ssid, p->ssid_len, hex);
    fmt_snprintf(path, sizeof path, PROFILES "\\%s", hex);
    cm_kset(path, "SSID", REG_BINARY, p->ssid, p->ssid_len);
    reg_dw(path, "Security", p->have_pmk || p->password[0] ? (sae_used ? WIFI_SEC_WPA3_SAE : WIFI_SEC_WPA2_PSK) : WIFI_SEC_OPEN);
    reg_dw(path, "AutoConnect", p->auto_connect);
    fmt_snprintf(path, sizeof path, SECRETS "\\%s", hex);
    cm_kdel(path, NULL);
    /* the PMK is what WPA2 needs; the passphrase itself is what WPA3 (SAE) needs for every connection, and what
     * lets a WPA2 network be joined as WPA3 the day its access point offers it */
    if (p->have_pmk && (n = protect(hex, p->pmk, 32, blob)) > 0) cm_kset(path, "PMK", REG_BINARY, blob, (u32)n);
    if (p->password[0] && (n = protect(hex, p->password, (int)strlen(p->password), blob)) > 0) cm_kset(path, "Password", REG_BINARY, blob, (u32)n);
    tls_wipe(blob, sizeof blob);
}

static u32 loaded_security;                               /* the Security value of the profile profile_load read last */
static int profile_load(const u8 *ssid, int len, wifi_profile *p)
{
    char path[160], hex[70];
    u8 blob[128];
    u32 type, size = 4, sec = 0, ac = 1;
    int n;
    hexname(ssid, len, hex);
    fmt_snprintf(path, sizeof path, PROFILES "\\%s", hex);
    if (cm_kget(path, "Security", &type, &sec, &size) != 0) return 0;
    size = 4; cm_kget(path, "AutoConnect", &type, &ac, &size);
    memset(p, 0, sizeof *p);
    memcpy(p->ssid, ssid, (size_t)len); p->ssid_len = (u8)len;
    p->sec = sec == WIFI_SEC_OPEN ? WIFI_SEC_OPEN : 0xFF;
    p->auto_connect = (u8)ac;
    loaded_security = sec;
    fmt_snprintf(path, sizeof path, SECRETS "\\%s", hex);
    size = sizeof blob;
    if (cm_kget(path, "PMK", &type, blob, &size) == 0 && unprotect(hex, blob, (int)size, p->pmk, 32) == 32) p->have_pmk = 1;
    size = sizeof blob;
    if (cm_kget(path, "Password", &type, blob, &size) == 0 && (n = unprotect(hex, blob, (int)size, p->password, sizeof p->password - 1)) > 0) p->password[n] = 0;
    else p->password[0] = 0;
    if (sec != WIFI_SEC_OPEN && !p->have_pmk && !p->password[0]) klog("wifi", "the saved key of \"%s\" cannot be read (another machine key?): the passphrase is needed again\n", p->ssid);
    return 1;
}

static int profile_forget(const u8 *ssid, int len)
{
    char path[160], hex[70];
    hexname(ssid, len, hex);
    fmt_snprintf(path, sizeof path, SECRETS "\\%s", hex);
    cm_kdel(path, NULL);
    fmt_snprintf(path, sizeof path, PROFILES "\\%s", hex);
    return cm_kdel(path, NULL) == 0;
}

static int profile_enum(wlan_profile *out, int max)
{
    char name[80];
    int n = 0;
    for (u32 i = 0; n < max && cm_kenum(PROFILES, i, 0, name, sizeof name) == 0; i++) {
        wifi_profile p;
        u8 ssid[32];
        int len = name[0] == '_' ? 0 : unhexname(name, ssid);
        if (!profile_load(ssid, len, &p)) continue;
        memset(&out[n], 0, sizeof out[n]);
        memcpy(out[n].ssid, ssid, (size_t)len); out[n].ssid_len = (u8)len;
        out[n].security = (u8)loaded_security;
        out[n].auto_connect = p.auto_connect; out[n].has_key = p.have_pmk;
        n++;
    }
    return n;
}

/* ---- status ------------------------------------------------------------------------------------- */
static void fill_status(wlan_status *s)
{
    memset(s, 0, sizeof *s);
    fmt_snprintf(s->adapter, sizeof s->adapter, "%s", dev ? dev->name : adapter_desc);
    if (!dev) { s->present = (u8)(adapter_start && !bringup_failed ? 2 : 0); return; }   /* 2: found, still starting */
    NET_LOCK();
    s->present = 1;
    s->state = (u8)dev->state;
    memcpy(s->mac, dev->mac, 6);
    s->error = (u32)dev->last_error; s->reason = dev->last_error == WIFI_ERR_AUTH_REJECTED || dev->last_error == WIFI_ERR_ASSOC_REJECTED ? dev->last_status : dev->last_reason;
    s->scan_seq = (u32)dev->scan_seq; s->scanning = (u32)dev->scanning;
    if (dev->state >= WIFI_JOINING) {
        memcpy(s->ssid, dev->bss.ssid, 32); s->ssid_len = dev->bss.ssid_len;
        memcpy(s->bssid, dev->bss.bssid, 6);
        s->channel = dev->bss.channel; s->band = dev->bss.band;
        s->rssi = dev->state == WIFI_CONNECTED ? dev->rssi_avg : dev->bss.rssi;
        s->signal = (u8)wifi_signal_percent(s->rssi);
        s->security = dev->akm == AKM_SAE ? WIFI_SEC_WPA3_SAE : dev->akm ? WIFI_SEC_WPA2_PSK : WIFI_SEC_OPEN;
        s->akm = (u8)dev->akm;
    } else if (dev->have_prof) { memcpy(s->ssid, dev->prof.ssid, 32); s->ssid_len = dev->prof.ssid_len; }
    if (dev->nif && dev->state == WIFI_CONNECTED) s->ip = dev->nif->ip;
    NET_UNLOCK();
}

int wifi_tray_status(int *state, int *signal_percent, char *ssid, int max)
{
    wlan_status s;
    fill_status(&s);
    if (!s.present) return 0;
    if (state) *state = s.state;
    if (signal_percent) *signal_percent = s.signal;
    if (ssid && max > 0) { int n = s.ssid_len < max - 1 ? s.ssid_len : max - 1; memcpy(ssid, s.ssid, (size_t)n); ssid[n] = 0; }
    return 1;
}

static void publish_status(void)
{
    static wlan_status last;
    static int have_last;
    wlan_status s;
    char t[40];
    fill_status(&s);
    last_status = tick_ms();
    /* the registry is written to disk after a change: only write when something a user would see changed
     * (the signal as "bars", not every dBm) */
    s.signal = (u8)(s.state == WIFI_CONNECTED ? (s.signal + 12) / 25 * 25 : 0);
    s.rssi = 0; s.scanning = 0; s.ip = 0;
    if (have_last && !memcmp(&s, &last, sizeof s)) return;
    last = s; have_last = 1;
    reg_dw(STATUS, "Present", s.present);
    reg_sz(STATUS, "Adapter", s.adapter);
    reg_dw(STATUS, "State", s.state);
    reg_sz(STATUS, "StateName", wifi_state_names[s.state]);
    cm_kset(STATUS, "SSID", REG_BINARY, s.ssid, s.ssid_len);
    reg_dw(STATUS, "SignalBars", s.signal / 25);
    reg_dw(STATUS, "Channel", s.channel);
    reg_sz(STATUS, "Security", wifi_sec_names[s.security]);
    reg_dw(STATUS, "Error", s.error);
    reg_sz(STATUS, "ErrorName", wifi_err_names[s.error < 13 ? s.error : 0]);
    reg_dw(STATUS, "ScanSeq", s.scan_seq);
    fmt_snprintf(t, sizeof t, "%02X-%02X-%02X-%02X-%02X-%02X", s.mac[0], s.mac[1], s.mac[2], s.mac[3], s.mac[4], s.mac[5]);
    reg_sz(STATUS, "MacAddress", t);
}

static int status_dirty;
static void on_change(wifi_dev *d) { (void)d; status_dirty = 1; }

/* a saved network in range and nothing else to do: join it */
static void auto_connect(u64 now)
{
    static wifi_bss list[WIFI_BSS_MAX];
    if (!dev || dev->state != WIFI_DISCONNECTED || dev->have_prof || dev->scanning || now < next_auto) return;
    if (dev->last_error == WIFI_ERR_USER) return;                          /* the user disconnected: stay disconnected */
    next_auto = now + 20000;
    int n = wifi_get_bss_list(dev, list, WIFI_BSS_MAX);
    for (int i = 0; i < n; i++) {
        wifi_profile p;
        if (now - list[i].last_seen > 30000 || !profile_load(list[i].ssid, list[i].ssid_len, &p) || !p.auto_connect) continue;
        klog("wifi", "saved network \"%s\" is in range: connecting\n", list[i].ssid);
        wifi_request_connect(dev, &p);
        return;
    }
    wifi_request_scan(dev);
    next_auto = now + (n ? 30000 : 3000);
}

static void wifi_thread(void *arg)
{
    (void)arg;
    /* firmware files and saved networks live on C: - wait for it (the boot thread mounts volumes after the drivers) */
    for (int i = 0; i < 300 && !fs_volume('C'); i++) sleep_ms(100);
    sleep_ms(300);
    dev = adapter_start(adapter_arg);
    bringup_done = 1;
    if (!dev) {
        bringup_failed = 1;
        klog("wifi", "%s: not started (see the messages above); \"wifi status\" shows this again\n", adapter_desc);
        reg_dw(STATUS, "Present", 0);
        return;
    }
    dev->on_change = on_change;
    publish_status();
    next_auto = tick_ms() + 1000;
    for (;;) {
        kevent_wait(&wifi_ev, 10);
        wifi_run(dev);
        u64 now = tick_ms();
        if (dev->state == WIFI_CONNECTED && !saved_for_current) { profile_save(&dev->prof, dev->akm == AKM_SAE); saved_for_current = 1; }
        if (dev->state != WIFI_CONNECTED) saved_for_current = 0;
        auto_connect(now);
        if (status_dirty || now - last_status > 3000) { status_dirty = 0; publish_status(); }
    }
}

void wifi_kernel_add_adapter(const char *desc, wifi_dev *(*start)(void *arg), void *arg)
{
    if (adapter_start) { klog("wifi", "a second Wi-Fi adapter (%s) is ignored\n", desc); return; }
    adapter_start = start; adapter_arg = arg; adapter_desc = desc;
    kevent_init(&wifi_ev, 0, 0);
    thread_started = kthread_create("wifi", wifi_thread, NULL) > 0;
}

/* ---- requests (shell, system calls) ---------------------------------------------------------- */
static int do_connect(const u8 *ssid, int len, const char *pass)
{
    wifi_profile p;
    char name[33];
    if (!dev) return 1167;                                                 /* ERROR_DEVICE_NOT_CONNECTED */
    if (len < 0 || len > 32) return 87;
    memcpy(name, ssid, (size_t)len); name[len] = 0;
    if (pass && pass[0]) {
        size_t pl = strlen(pass);
        if (pl < 8 || pl > 64) return 86;                                  /* ERROR_INVALID_PASSWORD: WPA passphrases are 8..63 characters */
        wifi_make_profile(&p, name, pass);                                 /* PBKDF2: 4096 rounds */
        p.ssid_len = (u8)len; memcpy(p.ssid, ssid, (size_t)len);
        if (pl == 64 && !p.have_pmk) return 86;
    } else if (!profile_load(ssid, len, &p)) { wifi_make_profile(&p, name, NULL); p.ssid_len = (u8)len; memcpy(p.ssid, ssid, (size_t)len); }
    saved_for_current = 0;
    wifi_request_connect(dev, &p);
    wifi_kernel_wake();
    return 0;
}

static int net_list(wlan_network *out, int max)
{
    wifi_bss *l = kmalloc(sizeof(wifi_bss) * WIFI_BSS_MAX);
    int count = 0;
    if (!dev || !l) { if (l) kfree(l); return 0; }
    int n = wifi_get_bss_list(dev, l, WIFI_BSS_MAX);
    for (int i = 0; i < n; i++) {
        wifi_bss *b = &l[i];
        wifi_profile p;
        int k;
        if (!b->ssid_len) continue;                                        /* hidden networks have no name to show */
        for (k = 0; k < count; k++) if (out[k].ssid_len == b->ssid_len && !memcmp(out[k].ssid, b->ssid, b->ssid_len) && out[k].security == b->sec) break;
        if (k < count) { out[k].bss_count++; continue; }                   /* strongest first: this one is weaker */
        if (count >= max) break;
        wlan_network *o = &out[count++];
        memset(o, 0, sizeof *o);
        memcpy(o->ssid, b->ssid, b->ssid_len); o->ssid_len = b->ssid_len;
        o->security = b->sec; o->channel = b->channel; o->band = b->band;
        memcpy(o->bssid, b->bssid, 6);
        o->rssi = b->rssi; o->signal = (u8)wifi_signal_percent(b->rssi);
        o->ht = b->ht; o->vht = b->vht; o->he = b->he; o->bss_count = 1;
        if (dev->state == WIFI_CONNECTED && dev->bss.ssid_len == b->ssid_len && !memcmp(dev->bss.ssid, b->ssid, b->ssid_len)) o->flags |= WLAN_NET_CONNECTED;
        if (profile_load(b->ssid, b->ssid_len, &p)) o->flags |= WLAN_NET_HAS_PROFILE;
        if (b->sec == WIFI_SEC_OPEN || ((b->sec == WIFI_SEC_WPA2_PSK || b->sec == WIFI_SEC_WPA3_SAE) && (b->pairwise & (1u << CIPHER_CCMP)) && b->group == CIPHER_CCMP))
            o->flags |= WLAN_NET_CONNECTABLE;
        if (b->akms & (1u << AKM_SAE)) o->flags |= WLAN_NET_SAE;
    }
    kfree(l);
    return count;
}

static u64 sc_status(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    wlan_status s;
    (void)a3; (void)a4; (void)a5; (void)a6;
    fill_status(&s);
    if (a2 < sizeof s || copy_to_user((void *)a1, &s, sizeof s) < 0) return 0;
    return s.present;
}
static u64 sc_scan(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!dev) return 1167;
    wifi_request_scan(dev);
    wifi_kernel_wake();
    return 0;
}
static u64 sc_list(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (a2 > 64) a2 = 64;
    wlan_network *l = kmalloc(sizeof(wlan_network) * 64);
    if (!l) return 0;
    int n = net_list(l, (int)a2);
    if (n && copy_to_user((void *)a1, l, sizeof(wlan_network) * (size_t)n) < 0) n = 0;
    kfree(l);
    return (u64)n;
}
static u64 sc_connect(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    u8 ssid[32];
    char pass[80];
    (void)a4; (void)a5; (void)a6;
    if (a2 > 32 || copy_from_user(ssid, (void *)a1, a2) < 0) return 87;
    pass[0] = 0;
    if (a3) {
        int i = 0;
        for (; i < 79; i++) { if (copy_from_user(&pass[i], (const char *)a3 + i, 1) < 0) return 87; if (!pass[i]) break; }
        pass[i] = 0;
    }
    int r = do_connect(ssid, (int)a2, pass);
    tls_wipe(pass, sizeof pass);
    return (u64)r;
}
static u64 sc_disconnect(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    if (!dev) return 1167;
    wifi_request_disconnect(dev);
    wifi_kernel_wake();
    return 0;
}
static u64 sc_profiles(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    wlan_profile l[32];
    (void)a3; (void)a4; (void)a5; (void)a6;
    int n = profile_enum(l, a2 < 32 ? (int)a2 : 32);
    if (n && copy_to_user((void *)a1, l, sizeof(wlan_profile) * (size_t)n) < 0) n = 0;
    return (u64)n;
}
static u64 sc_forget(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    u8 ssid[32];
    (void)a3; (void)a4; (void)a5; (void)a6;
    if (a2 > 32 || copy_from_user(ssid, (void *)a1, a2) < 0) return 87;
    if (dev && dev->have_prof && dev->prof.ssid_len == a2 && !memcmp(dev->prof.ssid, ssid, a2)) { wifi_request_disconnect(dev); wifi_kernel_wake(); }
    return profile_forget(ssid, (int)a2) ? 0 : 1168;
}

static int user_string(char *out, int max, u64 uptr)
{
    int i = 0;
    out[0] = 0;
    if (!uptr) return 0;
    for (; i < max - 1; i++) { if (copy_from_user(&out[i], (const char *)uptr + i, 1) < 0) return -1; if (!out[i]) break; }
    out[i] = 0;
    return i;
}
/* save a network without connecting to it (WlanSetProfile) */
static u64 sc_setprofile(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    u8 ssid[33];
    char pass[80];
    wifi_profile p;
    (void)a5; (void)a6;
    if (!a2 || a2 > 32 || copy_from_user(ssid, (void *)a1, a2) < 0 || user_string(pass, sizeof pass, a3) < 0) return 87;
    ssid[a2] = 0;
    size_t pl = strlen(pass);
    if (pl && (pl < 8 || pl > 64)) return 86;
    wifi_make_profile(&p, (char *)ssid, pl ? pass : NULL);
    p.ssid_len = (u8)a2; memcpy(p.ssid, ssid, a2);
    tls_wipe(pass, sizeof pass);
    if (pl == 64 && !p.have_pmk) return 86;
    p.auto_connect = a4 ? 1 : 0;
    profile_save(&p, 0);
    tls_wipe(&p, sizeof p);
    status_dirty = 1;
    return 0;
}
static u64 sc_getprofile(u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6)
{
    u8 ssid[32];
    char path[160], hex[70];
    wlan_profile_data o;
    u32 type, size = 4, v = 0;
    (void)a5; (void)a6;
    if (a2 > 32 || a4 < sizeof o || copy_from_user(ssid, (void *)a1, a2) < 0) return 87;
    hexname(ssid, (int)a2, hex);
    memset(&o, 0, sizeof o);
    fmt_snprintf(path, sizeof path, PROFILES "\\%s", hex);
    if (cm_kget(path, "Security", &type, &v, &size) != 0) return 1168;
    o.security = (u8)v;
    size = 4; v = 1; cm_kget(path, "AutoConnect", &type, &v, &size); o.auto_connect = (u8)v;
    fmt_snprintf(path, sizeof path, SECRETS "\\%s", hex);
    size = sizeof o.key;
    if (cm_kget(path, "Password", &type, o.key, &size) == 0 && size <= sizeof o.key) { o.key_kind = 1; o.key_len = (u8)size; }
    else { size = sizeof o.key; if (cm_kget(path, "PMK", &type, o.key, &size) == 0 && size <= sizeof o.key) { o.key_kind = 2; o.key_len = (u8)size; } }
    return copy_to_user((void *)a3, &o, sizeof o) < 0 ? 87 : 0;
}

/* ---- the shell ------------------------------------------------------------------------------------ */
static const char *word(const char *s, char *out, int max)       /* next word; "quoted words" keep their spaces */
{
    int n = 0;
    while (*s == ' ') s++;
    if (*s == '"') { for (s++; *s && *s != '"' && n < max - 1; s++) out[n++] = *s; if (*s == '"') s++; }
    else for (; *s && *s != ' ' && n < max - 1; s++) out[n++] = *s;
    out[n] = 0;
    return s;
}

static void show_status(void)
{
    wlan_status s;
    char ip[16];
    fill_status(&s);
    if (!s.present) {
        if (bringup_failed) kprintf("Wi-Fi: %s was found but could not be started (firmware in C:\\PORTALS\\FIRMWARE? see the [iwl] lines of the boot log).\n", adapter_desc);
        else kprintf("Wi-Fi: no adapter this system has a driver for.\n");
        return;
    }
    if (s.present == 2) { kprintf("Wi-Fi: %s is starting...\n", s.adapter); return; }
    kprintf("Wi-Fi adapter: %s, MAC %02x:%02x:%02x:%02x:%02x:%02x\n", s.adapter, s.mac[0], s.mac[1], s.mac[2], s.mac[3], s.mac[4], s.mac[5]);
    kprintf("  state: %s", wifi_state_names[s.state]);
    if (s.state >= WIFI_JOINING) {
        kprintf(" - \"%s\" (%02x:%02x:%02x:%02x:%02x:%02x), channel %d, %d dBm (%d %%), %s", s.ssid, s.bssid[0], s.bssid[1], s.bssid[2], s.bssid[3], s.bssid[4], s.bssid[5],
                s.channel, s.rssi, s.signal, wifi_sec_names[s.security]);
        if (s.ip) kprintf(", IP %s", ip_str(s.ip, ip));
    }
    kprintf("\n");
    if (s.state != WIFI_CONNECTED && s.error) kprintf("  last attempt: %s (code %u)\n", wifi_err_names[s.error < 13 ? s.error : 0], s.reason);
    if (dev) kprintf("  frames: %u received, %u sent, %u undecryptable, %u replays dropped; %d reconnects, %u roams\n", dev->rx_data, dev->tx_data, dev->rx_decrypt_fail, dev->rx_replay, dev->reconnects, dev->roams);
}

static void show_networks(void)
{
    wlan_network *l = kmalloc(sizeof(wlan_network) * 64);
    if (!l) return;
    int n = net_list(l, 64);
    kprintf("  %-32s  signal  channel  security\n", "network");
    for (int i = 0; i < n; i++) {
        char name[33];
        memcpy(name, l[i].ssid, l[i].ssid_len); name[l[i].ssid_len] = 0;
        kprintf("%s %-32s  %3d %%   %3d      %s%s%s%s\n", l[i].flags & WLAN_NET_CONNECTED ? "*" : " ", name, l[i].signal, l[i].channel,
                wifi_sec_names[l[i].security], l[i].flags & WLAN_NET_SAE && l[i].security == WIFI_SEC_WPA2_PSK ? " / WPA3" : "",
                l[i].flags & WLAN_NET_HAS_PROFILE ? " (saved)" : "", l[i].flags & WLAN_NET_CONNECTABLE ? "" : " - not supported");
    }
    if (!n) kprintf("  (no networks found)\n");
    kfree(l);
}

static void wifi_cmd(const char *args)
{
    char cmd[16], a1[80], a2[80];
    args = word(args, cmd, sizeof cmd);
    if (!cmd[0] || !strcmp(cmd, "status")) { show_status(); return; }
    if (!strcmp(cmd, "sim")) {
        extern void wifisim_create(void);
        if (adapter_start) { kprintf("there is a Wi-Fi adapter already (%s)\n", adapter_desc); return; }
        wifisim_create();
        for (int i = 0; i < 100 && !bringup_done; i++) sleep_ms(100);
        show_status();
        return;
    }
    if (!strcmp(cmd, "saved")) {
        wlan_profile l[32];
        int n = profile_enum(l, 32);
        for (int i = 0; i < n; i++) { char name[33]; memcpy(name, l[i].ssid, l[i].ssid_len); name[l[i].ssid_len] = 0; kprintf("  %-32s %s\n", name, wifi_sec_names[l[i].security]); }
        if (!n) kprintf("  (no saved networks)\n");
        return;
    }
    if (!strcmp(cmd, "forget")) {
        word(args, a1, sizeof a1);
        if (!a1[0] && dev && dev->have_prof) { memcpy(a1, dev->prof.ssid, dev->prof.ssid_len); a1[dev->prof.ssid_len] = 0; }
        if (!a1[0]) { kprintf("usage: wifi forget <ssid>\n"); return; }
        if (dev && dev->have_prof && !strcmp((char *)dev->prof.ssid, a1)) { wifi_request_disconnect(dev); wifi_kernel_wake(); }
        kprintf(profile_forget((u8 *)a1, (int)strlen(a1)) ? "forgot \"%s\"\n" : "\"%s\" is not a saved network\n", a1);
        return;
    }
    if (!dev) { show_status(); if (!adapter_start) kprintf("(\"wifi sim\" creates a virtual adapter with simulated networks)\n"); return; }
    if (!strcmp(cmd, "scan")) {
        int seq = dev->scan_seq;
        wifi_request_scan(dev); wifi_kernel_wake();
        for (int i = 0; i < 100 && dev->scan_seq == seq; i++) sleep_ms(100);
        if (dev->scan_seq == seq) kprintf("the scan did not finish in 10 s; what is known so far:\n");
        show_networks();
    } else if (!strcmp(cmd, "connect")) {
        args = word(args, a1, sizeof a1);
        word(args, a2, sizeof a2);
        if (!a1[0]) { kprintf("usage: wifi connect <ssid> [passphrase]   (\"quotes\" around names with spaces)\n"); return; }
        int r = do_connect((u8 *)a1, (int)strlen(a1), a2);
        if (r == 86) { kprintf("a WPA passphrase has 8 to 63 characters (or 64 hex digits)\n"); return; }
        if (r) { kprintf("could not start (error %d)\n", r); return; }
        kprintf("connecting to \"%s\"...\n", a1);
        sleep_ms(300);
        for (int i = 0; i < 250; i++) {
            if (dev->state == WIFI_CONNECTED) break;
            if (dev->state == WIFI_DISCONNECTED && dev->last_error && !dev->reconnect_at && !dev->req_connect) break;
            sleep_ms(100);
        }
        if (dev->state == WIFI_CONNECTED) {
            for (int i = 0; i < 100 && !dev->nif->ip; i++) sleep_ms(100);
            show_status();
        } else kprintf("not connected: %s\n", dev->last_error ? wifi_err_names[dev->last_error] : wifi_state_names[dev->state]);
    } else if (!strcmp(cmd, "disconnect")) { wifi_request_disconnect(dev); wifi_kernel_wake(); kprintf("disconnected\n"); }
    else if (!strcmp(cmd, "list")) show_networks();
    else if (!strcmp(cmd, "debug")) { show_status(); if (dev->ops->dump) dev->ops->dump(dev); }
    else if (!strcmp(cmd, "verbose")) { word(args, a1, sizeof a1); wifi_verbose = strcmp(a1, "off") != 0; kprintf("wifi: verbose %s\n", wifi_verbose ? "on" : "off"); }
    else if (!strcmp(cmd, "powersave")) { word(args, a1, sizeof a1); wifi_set_power_save(dev, strcmp(a1, "off") != 0); kprintf("wifi: power save %s\n", dev->ps_wanted ? "on" : "off"); }
    else if (!strcmp(cmd, "ht")) { word(args, a1, sizeof a1); wifi_ht_mode = strcmp(a1, "off") != 0; kprintf("wifi: 802.11n (HT) %s for the next connection\n", wifi_ht_mode ? "on" : "off"); }
    else kprintf("wifi scan | list | connect <ssid> [passphrase] | disconnect | status | saved | forget <ssid> | debug | verbose on|off | powersave on|off | ht on|off | sim (a virtual adapter with simulated networks, for machines without Wi-Fi)\n");
}

static int wifi_service_init(void)
{
    ksyscall_register(WLAN_SYS_STATUS, sc_status);
    ksyscall_register(WLAN_SYS_SCAN, sc_scan);
    ksyscall_register(WLAN_SYS_LIST, sc_list);
    ksyscall_register(WLAN_SYS_CONNECT, sc_connect);
    ksyscall_register(WLAN_SYS_DISCONNECT, sc_disconnect);
    ksyscall_register(WLAN_SYS_PROFILES, sc_profiles);
    ksyscall_register(WLAN_SYS_FORGET, sc_forget);
    ksyscall_register(WLAN_SYS_SETPROFILE, sc_setprofile);
    ksyscall_register(WLAN_SYS_GETPROFILE, sc_getprofile);
    kapi_shell_command("wifi", "Wi-Fi: wifi scan | connect <ssid> [passphrase] | disconnect | status | saved | forget <ssid> | debug", wifi_cmd);
    return 0;
}

static driver_t wifi_service = { "wifi", wifi_service_init, NULL };
KAPI_DRIVER(wifi_service);
