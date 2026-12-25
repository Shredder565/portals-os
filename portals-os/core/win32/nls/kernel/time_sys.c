/*
 * time_sys.c - the machine's time zone and clock.
 *
 *   - The time zone (HKLM\SYSTEM\CurrentControlSet\Control\TimeZoneInformation, Windows' values): rules of each year from
 *     ../tz.h, or a program's own (SetTimeZoneInformation). A thread keeps the current offset in KUSER_SHARED_DATA
 *     (TimeZoneBias, TimeZoneId) and changes it when daylight saving begins and ends.
 *   - The clock on the board (CMOS) has UTC, or local time as Windows wants it: the value RealTimeIsUniversal (1 = UTC, the
 *     default here; Settings > Time has a switch for machines that also run Windows). With local time the clock is put
 *     right at boot, and set anew when the offset changes. Whoever changes the time changes the board's clock, too.
 *   - SNTP: once there is an address, the time is asked from a server (HKLM\...\Services\W32Time\Parameters: NtpServer,
 *     Type = NTP or NoSync), then every four hours; ../kernel/sntp.h says which replies count. A difference of over
 *     15 hours needs two replies that agree. Nothing is sent while no interface is up.
 */
#include "../../../src/kapi.h"
#include "../../../net/net.h"
#include "../../../net/sock.h"
#include "../tz.h"
#include "sntp.h"

int  cm_kget(const char *path, const char *value, u32 *type, void *buf, u32 *size);
int  cm_kset(const char *path, const char *value, u32 type, const void *data, u32 size);
void kuser_set_timezone(s64 bias_100ns, u32 id);
int  se_priv_held(u32 luid);
u8   cmos_read(u8 r);
void cmos_write(u8 r, u8 v);
u32  se_set_time(u64 ft);                                            /* src/se.c: change the system time (no check of rights) */
void tls_random(void *buf, size_t n);                                /* drivers/net/wifi/wifi_kernel.c */

#define TZ_KEY  "MACHINE\\SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation"
#define NTP_KEY "MACHINE\\SYSTEM\\CurrentControlSet\\Services\\W32Time\\Parameters"
#define SE_SYSTEMTIME 12
#define SE_TIMEZONE   34

static struct { int zone, no_dst, rtc_local; tz_info own; } cfg = { .zone = -1 };
static spinlock_t lk;
static s32 now_bias;
static nt_ntp ntp;
static kevent_t kick;
static volatile int ask_now, up;

/* ---- for the registry (src/cm.c): HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Time Zones ---- */
int nls_tz_count(void) { return TZ_ZONES; }
void nls_tz_entry(int i, const char **key, const char **label, int *first, int *last)
{
    *key = tz_zones[i].key; *label = tz_zones[i].label;
    *first = tz_zones[i].count > 1 ? 2000 : 0; *last = 2030;
}
void nls_tz_rules(int i, int year, u8 tzi[44], wchar std[32], wchar dlt[32])
{
    tz_info z;
    int y = year;
    if (!y) y = tz_year_of((s64)filetime_now());
    tz_fill(i, y, &z);
    memcpy(tzi, &z.bias, 4); memcpy(tzi + 4, &z.std_bias, 4); memcpy(tzi + 8, &z.day_bias, 4);
    memcpy(tzi + 12, &z.std_date, 16); memcpy(tzi + 28, &z.day_date, 16);
    if (std) memcpy(std, z.std_name, 64);
    if (dlt) memcpy(dlt, z.day_name, 64);
}

/* ---- the time zone ---- */
static void rules_now(tz_info *z)                                    /* those of the current year */
{
    if (cfg.zone >= 0) tz_fill(cfg.zone, tz_year_of((s64)filetime_now()), z); else *z = cfg.own;
    if (cfg.no_dst) { z->std_date.month = z->day_date.month = 0; z->day_bias = 0; }
}
static u32 wlen(const wchar *s) { u32 n = 0; while (s[n]) n++; return n; }
static void save_zone(void)
{
    tz_info z;
    rules_now(&z);
    u32 off = cfg.no_dst ? 1 : 0;
    wchar key[128];
    tz_text(key, cfg.zone >= 0 ? tz_zones[cfg.zone].key : "", 128);
    cm_kset(TZ_KEY, "Bias", 4, &z.bias, 4); cm_kset(TZ_KEY, "StandardBias", 4, &z.std_bias, 4); cm_kset(TZ_KEY, "DaylightBias", 4, &z.day_bias, 4);
    cm_kset(TZ_KEY, "StandardName", 1, z.std_name, (wlen(z.std_name) + 1) * 2); cm_kset(TZ_KEY, "DaylightName", 1, z.day_name, (wlen(z.day_name) + 1) * 2);
    cm_kset(TZ_KEY, "StandardStart", 3, &z.std_date, 16); cm_kset(TZ_KEY, "DaylightStart", 3, &z.day_date, 16);
    cm_kset(TZ_KEY, "TimeZoneKeyName", 1, key, (wlen(key) + 1) * 2);
    cm_kset(TZ_KEY, "DynamicDaylightTimeDisabled", 4, &off, 4);
}
static void rtc_set(void);
/* the offset for now, into the page every program sees */
static void apply(int say)
{
    tz_info z;
    int id;
    u64 fl_ = spin_lock_irqsave(&lk);
    rules_now(&z);
    s32 b = tz_bias_at(&z, (s64)filetime_now(), 0, &id);
    int changed = b != now_bias;
    now_bias = b;
    spin_unlock_irqrestore(&lk, fl_);
    kuser_set_timezone(b * TZ_MIN, (u32)id);
    if (!changed && !say) return;
    cm_kset(TZ_KEY, "ActiveTimeBias", 4, &b, 4);
    char nm[64];
    int k = 0;
    const wchar *w = id == 2 ? z.day_name : z.std_name;
    for (; w[k] && k < 63; k++) nm[k] = w[k] < 127 ? (char)w[k] : '?';
    nm[k] = 0;
    klog("time", "time zone: %s, UTC%s%d:%02d\n", nm, b <= 0 ? "+" : "-", (b < 0 ? -b : b) / 60, (b < 0 ? -b : b) % 60);
    if (changed && cfg.rtc_local && up) rtc_set();
}

/* ---- the clock on the board ---- */
static void rtc_set(void)
{
    s64 ft = (s64)filetime_now() - (cfg.rtc_local ? now_bias * TZ_MIN : 0) + 5000000;
    int y = tz_year_of(ft), m = 12;
    s64 days = ft / 864000000000ll, sec = ft / 10000000 % 86400;
    while (m > 1 && tz_days(y, m, 1) > days) m--;
    u8 b = cmos_read(0x0B), v[7] = { (u8)(sec % 60), (u8)(sec / 60 % 60), (u8)(sec / 3600), (u8)((days + 1) % 7 + 1), (u8)(days - tz_days(y, m, 1) + 1), (u8)m, (u8)(y % 100) };
    int pm = 0;
    if (!(b & 2)) { pm = v[2] >= 12; v[2] = (u8)(v[2] % 12 ? v[2] % 12 : 12); }                 /* a 12-hour clock */
    if (!(b & 4)) for (int i = 0; i < 7; i++) v[i] = (u8)(v[i] / 10 << 4 | v[i] % 10);           /* BCD */
    if (pm) v[2] |= 0x80;
    static const u8 reg[7] = { 0, 2, 4, 6, 7, 8, 9 };
    cmos_write(0x0B, b | 0x80);                                      /* the clock stands still meanwhile */
    for (int i = 0; i < 7; i++) cmos_write(reg[i], v[i]);
    cmos_write(0x0B, b & 0x7F);
}
/* se.c, after the system time was changed */
void time_was_set(void) { if (up) { rtc_set(); apply(0); } }

/* ---- the settings, at boot (src/cm.c: the registry is there, no program runs yet) ---- */
void time_settings_loaded(void)
{
    u32 type = 0, v = 0, sz = 4;
    wchar key[128];
    memset(key, 0, sizeof key);
    sz = sizeof key - 2;
    cfg.zone = !cm_kget(TZ_KEY, "TimeZoneKeyName", &type, key, &sz) && type == 1 && key[0] ? tz_find(key) : -1;
    sz = 4;
    if (!cm_kget(TZ_KEY, "DynamicDaylightTimeDisabled", &type, &v, &sz) && type == 4) cfg.no_dst = v == 1 && cfg.zone >= 0;
    if (cfg.zone < 0) {                                              /* a program's own rules; or an offset an older Portals saved */
        tz_info *z = &cfg.own;
        sz = 4; if (!cm_kget(TZ_KEY, "Bias", &type, &v, &sz) && type == 4 && (s32)v > -24 * 60 && (s32)v < 24 * 60) z->bias = (s32)v;
        sz = 4; if (!cm_kget(TZ_KEY, "StandardBias", &type, &v, &sz) && type == 4) z->std_bias = (s32)v;
        sz = 4; if (!cm_kget(TZ_KEY, "DaylightBias", &type, &v, &sz) && type == 4) z->day_bias = (s32)v;
        sz = 16; if (cm_kget(TZ_KEY, "StandardStart", &type, &z->std_date, &sz) || sz != 16) z->std_date.month = 0;
        sz = 16; if (cm_kget(TZ_KEY, "DaylightStart", &type, &z->day_date, &sz) || sz != 16) z->day_date.month = 0;
        sz = 62; cm_kget(TZ_KEY, "StandardName", &type, z->std_name, &sz);
        sz = 62; cm_kget(TZ_KEY, "DaylightName", &type, z->day_name, &sz);
        if (z->std_date.month > 12 || z->day_date.month > 12) z->std_date.month = z->day_date.month = 0;
        if (key[0]) klog("time", "the registry names a time zone nobody knows; its offset is used\n");
    }
    sz = 4;
    cfg.rtc_local = !cm_kget(TZ_KEY, "RealTimeIsUniversal", &type, &v, &sz) && type == 4 && !v;
    if (cfg.rtc_local) {                                             /* what the board said was local time */
        s64 l = (s64)filetime_now();
        tz_info z;
        rules_now(&z);
        se_set_time((u64)(l + tz_bias_at(&z, l, 1, NULL) * TZ_MIN));
        klog("time", "the board's clock has local time\n");
    }
    apply(1);
    up = 1;
    kevent_set(&kick);
}

/* ---- SNTP ---- */
static int ntp_on(void)
{
    wchar t[16];
    u32 type = 0, sz = sizeof t - 2;
    memset(t, 0, sizeof t);
    return cm_kget(NTP_KEY, "Type", &type, t, &sz) || t[2] != 'S';   /* "NoSync" */
}
static void ntp_server(char *o, size_t n)
{
    wchar t[64];
    u32 type = 0, sz = sizeof t - 2;
    memset(t, 0, sizeof t);
    size_t k = 0;
    if (!cm_kget(NTP_KEY, "NtpServer", &type, t, &sz) && type == 1)
        for (; k < n - 1 && t[k] && t[k] != ',' && t[k] != ' '; k++) o[k] = t[k] < 127 && t[k] > 32 ? (char)t[k] : '?';     /* "name,0x9" */
    o[k] = 0;
    if (!k) strcpy(o, "time.cloudflare.com");
}
static int one_question(const char *server, s64 *offset)             /* SNTP_*, or -1: no answer */
{
    ip6_addr a[4];
    char host[64];
    u32 port = 0;
    strncpy(host, server, sizeof host - 1); host[sizeof host - 1] = 0;
    char *colon = NULL;
    int colons = 0;
    for (char *q = host; *q; q++) if (*q == ':') { colon = q; colons++; }
    if (colons != 1) colon = NULL;                                   /* "name:port" (an IPv6 address has more than one colon) */
    if (colon) { *colon = 0; for (const char *q = colon + 1; *q >= '0' && *q <= '9'; q++) port = port * 10 + (u32)(*q - '0'); }
    int n = dns_lookup(host, 0, a, 4, 5000), r = -1;
    for (int i = 0; i < n && r; i++) {
        net_sockaddr to, from;
        memset(&to, 0, sizeof to);
        int v4 = !memcmp(a[i].b, "\0\0\0\0\0\0\0\0\0\0\xFF\xFF", 12);
        to.family = v4 ? NET_AF_INET : NET_AF_INET6;
        to.port = port && port < 65536 ? (u16)port : 123;
        to.addr = a[i];
        int s = sock_socket_af(to.family, SOCK_DGRAM, &ntp);
        if (s < 0) return -1;
        u64 nonce;
        do tls_random(&nonce, 8); while (!nonce);
        u8 p[SNTP_LEN + 80];
        sntp_ask(p, nonce);
        sock_set_timeout(s, 3000, 3000);
        s64 t1 = (s64)filetime_now(), delay;
        if (!sock_connect_sa(s, &to) && sock_send(s, p, SNTP_LEN) == SNTP_LEN)
            for (int tries = 0; tries < 8 && r; tries++) {           /* (what is not a reply to our question does not end the waiting) */
                int k = sock_recvfrom_sa(s, p, sizeof p, &from);
                s64 t4 = (s64)filetime_now();
                if (k <= 0 || t4 - t1 > 30000000) break;
                int e = sntp_reply(p, (u32)k, nonce, t1, t4, offset, &delay);
                if (e == SNTP_NOT_OURS || e == SNTP_NOT_A_REPLY || e == SNTP_SHORT) continue;
                r = e;
                break;
            }
        sock_close(s);
        if (r == SNTP_GO_AWAY) return r;
    }
    return r;
}
static int online(void)
{
    netif *d = net_default_if();
    if (d && d->ip) return 1;
    ip6_addr a;
    return dns_servers(&a, 1) > 0;
}
static void ntp_thread(void *arg)
{
    (void)arg;
    u64 next = 0, pause = 60000;
    int was = 0;
    for (;;) {
        kevent_wait(&kick, up ? 15000 : KWAIT_INFINITE);
        if (!up) continue;
        apply(0);                                                    /* daylight saving begins or ends */
        ntp.enabled = (u32)ntp_on();
        if (!ntp.enabled) { ntp.state = 0; was = 0; ask_now = 0; continue; }
        if (!online()) { ntp.state = 1; was = 0; ask_now = 0; continue; }
        if (!was) { was = 1; next = tick_ms() + 5000 + (u64)(filetime_now() ^ tick_ms() * 2654435761u) % 10000; ntp.state = 2; }          /* not everybody at the same second after a power cut */
        if (!ask_now && tick_ms() < next) continue;
        ask_now = 0;
        s64 off = 0, off2;
        ntp_server(ntp.server, sizeof ntp.server);
        int r = one_question(ntp.server, &off);
        s64 far = 15ll * 3600 * 10000000;
        if (!r && (off > far || off < -far)) {                       /* a dead battery - or a liar: ask again */
            sleep_ms(2000);
            r = one_question(ntp.server, &off2);
            if (!r && (off2 - off > 10000000 || off - off2 > 10000000)) r = SNTP_NONSENSE;
        }
        if (r) {
            if (ntp.state != 4) klog("time", "no time from %s (%s)\n", ntp.server, r < 0 ? "no answer" : r == SNTP_GO_AWAY ? "it refused" : r == SNTP_UNSYNCHRONISED ? "it does not know it itself" : "a useless answer");
            ntp.state = 4;
            next = tick_ms() + (r == SNTP_GO_AWAY ? 24ull * 3600000 : pause);
            pause = pause < 3600000 ? pause * 2 : 3600000;
            continue;
        }
        s64 a = off < 0 ? -off : off;
        ntp.state = 3; ntp.last_offset_us = off / 10; ntp.count++;
        if (a > 200000) { se_set_time(filetime_now() + (u64)off); time_was_set(); }                    /* 20 ms: less is the way's own error */
        ntp.last_sync = (s64)filetime_now();
        klog("time", "%s: the clock was %s%lld.%03lld s %s\n", ntp.server, a > 200000 ? "" : "right (", a / 10000000, a / 10000 % 1000, a > 200000 ? off > 0 ? "slow" : "fast" : "off)");
        next = tick_ms() + 4ull * 3600000;
        pause = 60000;
    }
}

/* ---- the system call ---- */
static u64 k_time(u64 op, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)b; (void)c; (void)d; (void)e;
    switch (op) {
    case NT_TZ_GET: {
        tz_dyn *o = kzalloc(sizeof *o);
        if (!o) return 8;
        u64 fl_ = spin_lock_irqsave(&lk);
        rules_now(&o->i);
        int z = cfg.zone;
        o->no_dst = (u8)cfg.no_dst;
        spin_unlock_irqrestore(&lk, fl_);
        tz_text(o->key, z >= 0 ? tz_zones[z].key : "", 128);
        u64 r = copy_to_user((void *)a, o, sizeof *o) ? 998 : 0;
        kfree(o);
        return r;
    }
    case NT_TZ_SET: {
        if (!se_priv_held(SE_TIMEZONE)) return 1314;
        tz_dyn *n = kmalloc(sizeof *n);
        if (!n) return 8;
        u64 r = 0;
        if (copy_from_user(n, (void *)a, sizeof *n)) r = 998;
        n->key[127] = n->i.std_name[31] = n->i.day_name[31] = 0;
        int z = -1;
        if (!r && n->key[0] && (z = tz_find(n->key)) < 0) r = 87;
        if (!r && z < 0) {
            const tz_info *i = &n->i;
            if (i->bias <= -24 * 60 || i->bias >= 24 * 60 || i->std_bias < -720 || i->std_bias > 720 || i->day_bias < -720 || i->day_bias > 720) r = 87;
            const tz_systime *t[2] = { &i->std_date, &i->day_date };
            for (int k = 0; k < 2 && !r; k++) if (t[k]->month > 12 || t[k]->wday > 6 || t[k]->day > 31 || t[k]->hour > 23 || t[k]->minute > 59 || t[k]->second > 59 || t[k]->ms > 999) r = 87;
            if (!i->std_date.month != !i->day_date.month) r = 87;
        }
        if (!r) {
            u64 fl_ = spin_lock_irqsave(&lk);
            cfg.zone = z;
            cfg.no_dst = z >= 0 && n->no_dst;
            if (z < 0) cfg.own = n->i;
            spin_unlock_irqrestore(&lk, fl_);
            save_zone();
            now_bias = 0x7FFFFFFF;
            apply(1);
        }
        kfree(n);
        return r;
    }
    case NT_RTC:
        if (a) {
            if (!se_priv_held(SE_SYSTEMTIME)) return 0;
            u32 v = a == 2;
            cfg.rtc_local = !v;
            cm_kset(TZ_KEY, "RealTimeIsUniversal", 4, &v, 4);
            rtc_set();
            klog("time", "the board's clock has %s now\n", v ? "UTC" : "local time");
        }
        return cfg.rtc_local ? 1 : 2;
    case NT_NTP_STATUS:
        ntp.enabled = (u32)ntp_on();
        if (!ntp.server[0]) ntp_server(ntp.server, sizeof ntp.server);
        return copy_to_user((void *)a, &ntp, sizeof ntp) ? 998 : 0;
    case NT_NTP_ENABLE: {
        if (!se_priv_held(SE_SYSTEMTIME)) return 5;
        wchar t[8];
        tz_text(t, a ? "NTP" : "NoSync", 8);
        cm_kset(NTP_KEY, "Type", 1, t, (wlen(t) + 1) * 2);
        ask_now = a != 0;
        kevent_set(&kick);
        return 0;
    }
    case NT_NTP_NOW:
        if (!se_priv_held(SE_SYSTEMTIME)) return 5;
        ask_now = 1;
        kevent_set(&kick);
        return 0;
    }
    return 87;
}

/* the kernel's shell: clock [sync | on | off | server NAME | zone NAME | rtc utc|local] */
static int word_is(const char **s, const char *w) { size_t n = strlen(w); if (strncmp(*s, w, n) || ((*s)[n] && (*s)[n] != ' ')) return 0; *s += n; while (**s == ' ') ++*s; return 1; }
static void time_cmd(const char *args)
{
    while (*args == ' ') args++;
    if (word_is(&args, "sync")) { ask_now = 1; kevent_set(&kick); return; }
    if (word_is(&args, "on") || !strcmp(args, "off")) { k_time(NT_NTP_ENABLE, strcmp(args, "off") != 0, 0, 0, 0, 0); return; }
    if (word_is(&args, "server")) { wchar t[64]; tz_text(t, args, 64); cm_kset(NTP_KEY, "NtpServer", 1, t, (wlen(t) + 1) * 2); ask_now = 1; kevent_set(&kick); return; }
    if (word_is(&args, "rtc")) { k_time(NT_RTC, !strcmp(args, "local") ? 1 : 2, 0, 0, 0, 0); return; }
    if (word_is(&args, "zone")) {
        wchar t[128];
        tz_text(t, args, 128);
        int z = tz_find(t);
        for (int i = 0; i < TZ_ZONES && z < 0; i++) if (!strcmp(tz_zones[i].iana, args)) z = i;
        if (z < 0) { kprintf("clock: no such zone\n"); return; }
        u64 fl_ = spin_lock_irqsave(&lk); cfg.zone = z; cfg.no_dst = 0; spin_unlock_irqrestore(&lk, fl_);
        save_zone(); now_bias = 0x7FFFFFFF; apply(1);
        return;
    }
    tz_info z;
    rules_now(&z);
    static const char *const st[] = { "off", "no network", "waiting", "synchronised", "the last try failed" };
    kprintf("UTC%s%d:%02d, board clock: %s, SNTP: %s (%s, %llu times, last difference %lld ms)\n", now_bias <= 0 ? "+" : "-", (now_bias < 0 ? -now_bias : now_bias) / 60,
            (now_bias < 0 ? -now_bias : now_bias) % 60, cfg.rtc_local ? "local time" : "UTC", st[ntp.state], ntp.server, ntp.count, ntp.last_offset_us / 1000);
}

static int time_init(void)
{
    kevent_init(&kick, 0, 0);
    ksyscall_register(NLS_TIME_SYS, (ksyscall_fn)(void *)k_time);
    kapi_shell_command("clock", "the clock: clock [sync | on | off | server <name> | zone <name> | rtc utc|local]", time_cmd);
    return kthread_create("time", ntp_thread, NULL) < 0 ? -1 : 0;
}
static driver_t time_driver = { "time", time_init, NULL };
KAPI_DRIVER(time_driver);
