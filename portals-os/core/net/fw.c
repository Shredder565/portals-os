/*
 * fw.c - the inbound packet filter of the Portals network stack.
 *
 * Policy (like Windows Defender Firewall's defaults):
 *   - everything outbound is allowed, and what belongs to it comes back in:
 *     TCP segments of existing connections, UDP datagrams to a socket that has
 *     sent something ("related": DNS answers, DHCP, a client's replies);
 *   - loopback traffic (127/8, ::1, our own addresses) is never filtered;
 *   - ICMP / ICMPv6 (echo, neighbour discovery, errors) is allowed;
 *   - unsolicited inbound TCP connections and UDP datagrams are dropped
 *     silently (no RST, no port unreachable), unless a rule allows them:
 *     rules name an action (allow/block), a protocol (tcp/udp/any), a local
 *     port range and a program ("fwtest.exe", or "*" for any); block rules win.
 *   - listening sockets of the kernel itself (shell services such as echod,
 *     started by the administrator) are allowed;
 *   - a program that listens without an allowing rule is told so in the log
 *     once, and every dropped connection attempt is logged (rate-limited).
 * The rules live in the registry (HKLM\SYSTEM\CurrentControlSet\Services\
 * SharedAccess\Parameters\FirewallPolicy, our own value format) and are loaded
 * into this table from user mode (net/fwuser.c: at a program's first listen()
 * or bind(), and by firewall.exe), through the NET_SYS_FW system call.
 */
#include "sock.h"
#include "sock_sys.h"

#ifdef NET_HOST
int fw_enabled = 0;                               /* host unit tests: the stack as before, unless a test turns it on */
#else
int fw_enabled = 1;
#endif
static fw_rule rules[FW_MAX_RULES];
static int nrules, loaded;
static u64 blocked_count;

#define LOG_LINES 16
static char logbuf[LOG_LINES][120];
static int log_next;
static struct { u16 port; u8 proto; u64 window; int count; } rate[8];

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int app_eq(const char *rule, const char *app)
{
    if (!rule[0] || (rule[0] == '*' && !rule[1])) return 1;
    if (!app || !app[0]) return 0;
    for (; *rule && *app; rule++, app++) if (lc((u8)*rule) != lc((u8)*app)) return 0;
    return !*rule && !*app;
}

static int is_local_src(const ip6_addr *src)
{
    if (ip6_is_loopback(src)) return 1;
    if (ip6_is_v4(src)) {
        u32 v = ip6_v4(src);
        return (v >> 24) == 127 || ip_is_local(v);
    }
    return ip6_is_local(src);
}

static void fw_log(const char *line)
{
    size_t n = strlen(line);
    if (n >= sizeof logbuf[0]) n = sizeof logbuf[0] - 1;
    memcpy(logbuf[log_next], line, n);
    logbuf[log_next][n] = 0;
    log_next = (log_next + 1) % LOG_LINES;
    kprintf("[firewall] %s\n", line);
}

/* at most 3 messages per port and protocol every 10 seconds */
static int rate_ok(u8 proto, u16 port)
{
    u64 now = ng_now_ms();
    int slot = -1, oldest = 0;
    for (int i = 0; i < 8; i++) {
        if (rate[i].port == port && rate[i].proto == proto) { slot = i; break; }
        if (rate[i].window < rate[oldest].window) oldest = i;
    }
    if (slot < 0) { slot = oldest; rate[slot].port = port; rate[slot].proto = proto; rate[slot].window = now; rate[slot].count = 0; }
    if (now - rate[slot].window > 10000) { rate[slot].window = now; rate[slot].count = 0; }
    return rate[slot].count++ < 3;
}

/* 1 allow, 2 block, 0 no rule */
static int match(u8 proto, u16 port, const char *app)
{
    int r = 0;
    for (int i = 0; i < nrules; i++) {
        const fw_rule *x = &rules[i];
        if (x->proto && x->proto != proto) continue;
        if (port < x->port_lo || port > x->port_hi) continue;
        if (!app_eq(x->app, app)) continue;
        if (x->action == FW_BLOCK) return FW_BLOCK;
        r = FW_ALLOW;
    }
    return r;
}

static int decide(u8 proto, const ip6_addr *src, u16 sport, u16 dport, const char *app, int listener)
{
    if (!fw_enabled || is_local_src(src)) return 1;
    int m = match(proto, dport, app);
    if (m == FW_ALLOW) return 1;
    if (m != FW_BLOCK && listener && (!app || !app[0])) return 1;   /* the kernel's own services */
    blocked_count++;
    if (rate_ok(proto, dport)) {
        char a[IP6_STRLEN], line[120];
        net_addr_str(src, a);
        fmt_snprintf(line, sizeof line, "blocked inbound %s %s:%u -> port %u%s%s%s: %s", proto == IP_TCP ? "TCP" : "UDP", a, sport, dport,
                     app && app[0] ? " (" : "", app && app[0] ? app : "", app && app[0] ? ")" : "",
                     m == FW_BLOCK ? "a block rule" : listener ? "no rule allows it" : "nothing listens");
        fw_log(line);
    }
    return 0;
}

int fw_tcp_syn(const ip6_addr *src, u16 sport, u16 dport, const char *app) { return decide(IP_TCP, src, sport, dport, app, 1); }
int fw_udp_in(const ip6_addr *src, u16 sport, u16 dport, const char *app, int related)
{
    if (related && fw_enabled && match(IP_UDP, dport, app) != FW_BLOCK) return 1;
    return decide(IP_UDP, src, sport, dport, app, 1);
}
int fw_closed_port(u8 proto, const ip6_addr *src, u16 sport, u16 dport)
{
    if (!fw_enabled || is_local_src(src)) return 1;      /* answer (RST / port unreachable) */
    decide(proto, src, sport, dport, NULL, 0);
    return 0;                                             /* stealth: drop */
}

void fw_listen_notice(u8 proto, u16 port, const char *app)
{
    if (!fw_enabled || !app || !app[0]) return;
    if (match(proto, port, app) == FW_ALLOW) return;
    char line[120];
    fmt_snprintf(line, sizeof line, "%s listens on %s port %u: no rule allows inbound connections (firewall add NAME allow %s %u %s)",
                 app, proto == IP_TCP ? "TCP" : "UDP", port, proto == IP_TCP ? "tcp" : "udp", port, app);
    fw_log(line);
}

int fw_set_rules(const fw_rule *r, int n, int enabled)
{
    if (n < 0 || n > FW_MAX_RULES) return NET_EINVAL;
    NET_LOCK();
    for (int i = 0; i < n; i++) {
        rules[i] = r[i];
        rules[i].name[sizeof rules[i].name - 1] = 0;
        rules[i].app[sizeof rules[i].app - 1] = 0;
        if (rules[i].port_hi < rules[i].port_lo) rules[i].port_hi = rules[i].port_lo;
    }
    nrules = n;
    if (enabled >= 0) fw_enabled = enabled;
    int first = !loaded;
    loaded = 1;
    NET_UNLOCK();
    kprintf("[firewall] %s: %d rule%s from the registry, filtering %s\n", first ? "loaded" : "reloaded", n, n == 1 ? "" : "s",
            fw_enabled ? "on" : "off");
    return 0;
}

/* state for user mode: header, rules, then the log lines (NUL-separated) */
int fw_get_state(u8 *out, int max)
{
    fw_state_hdr h;
    int need = (int)sizeof h + nrules * (int)sizeof(fw_rule) + LOG_LINES * (int)sizeof logbuf[0];
    if (max < need) return NET_EMSGSIZE;
    NET_LOCK();
    h.enabled = (u32)fw_enabled; h.loaded = (u32)loaded; h.nrules = (u32)nrules; h.nlog = 0;
    h.blocked = blocked_count;
    u8 *p = out + sizeof h;
    memcpy(p, rules, (size_t)nrules * sizeof(fw_rule));
    p += nrules * (int)sizeof(fw_rule);
    for (int i = 0; i < LOG_LINES; i++) {
        const char *l = logbuf[(log_next + i) % LOG_LINES];
        if (!l[0]) continue;
        size_t n = strlen(l) + 1;
        memcpy(p, l, n);
        p += n;
        h.nlog++;
    }
    memcpy(out, &h, sizeof h);
    NET_UNLOCK();
    return (int)(p - out);
}
