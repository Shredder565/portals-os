/*
 * nettest.c - network commands for the kernel shell, and the self-test
 * that tests/net/net-test.py runs in QEMU:
 *
 *   net [-a]                    interfaces, IPv4 and IPv6 addresses, routers, DNS,
 *                               counters, TCP connections (-a: also the neighbour cache)
 *   ping [-4|-6] <host> [count] ICMP / ICMPv6 echo (names, IPv4 and IPv6 literals)
 *   ping6 <host> [count]        the same, IPv6 only
 *   nslookup <name>             DNS A and AAAA records (in the order programs get them)
 *   dns [server [port] | off]   show / set the DNS server (tests: a server on another port)
 *   wget <http://host[:port]/path>   HTTP/1.1 GET: size, CRC-32, speed ([v6] literals too)
 *   echod [port] [count]        TCP echo server (default port 7, 1 connection; IPv4 and IPv6)
 *   nettest <http-port> [dns-port] [name]   the IPv4 test, "NETTEST PASS/FAIL" lines
 *   nettest6 <http-port> <dns-port> [peer] [slirphttp]   the IPv6 test (tests/net/net-test.py)
 */
#include "sock.h"

static int fails;
static void result(int ok, const char *what, const char *detail)
{
    kprintf("NETTEST %s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail ? " " : "", detail ? detail : "");
    if (!ok) fails++;
}

/* ---- CRC-32 (IEEE, as zlib.crc32) ------------------------------------------ */
static u32 crc32_update(u32 crc, const u8 *p, int n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

/* ---- HTTP/1.1 GET ------------------------------------------------------------- */
typedef struct { u32 crc; u64 bytes; int status; char body[64]; ip6_addr addr; } http_result;

/* Connect to host (name, a.b.c.d or [v6]) and port: every address in RFC 6724 order until one answers. */
static int tcp_open(const char *host, u16 port, ip6_addr *used)
{
    ip6_addr addrs[8];
    u32 scope = 0;
    int n = ip6_parse_scoped(host, &addrs[0], &scope) ? 1 : dns_lookup(host, 0, addrs, 8, 5000), r = NET_EHOSTUNREACH;
    if (n < 0) return n;
    for (int i = 0; i < n; i++) {
        int v4 = ip6_is_v4(&addrs[i]);
        int s = sock_socket_af(v4 ? NET_AF_INET : NET_AF_INET6, SOCK_STREAM, NULL);
        if (s < 0) return s;
        sock_set_timeout(s, 10000, 10000);
        net_sockaddr a = { (u16)(v4 ? NET_AF_INET : NET_AF_INET6), port, scope, addrs[i] };
        if ((r = sock_connect_sa(s, &a)) == 0) { if (used) *used = addrs[i]; return s; }
        sock_close(s);
    }
    return r;
}

/* "http://host[:port]/path", host may be "[v6]": host (without brackets), port, path */
static int split_url(const char *url, char *host, int hostmax, u16 *port, const char **path)
{
    if (strncmp(url, "http://", 7)) return NET_EINVAL;
    const char *h = url + 7, *end;
    if (*h == '[') {
        end = ng_strchr(h, ']');
        if (!end || end - h - 1 >= hostmax) return NET_EINVAL;
        memcpy(host, h + 1, (size_t)(end - h - 1));
        host[end - h - 1] = 0;
        end++;
    } else {
        end = h;
        while (*end && *end != ':' && *end != '/') end++;
        if (end == h || end - h >= hostmax) return NET_EINVAL;
        memcpy(host, h, (size_t)(end - h));
        host[end - h] = 0;
    }
    *port = 80;
    if (*end == ':') *port = (u16)ng_strtoul(end + 1, &end, 10);
    *path = *end == '/' ? end : "/";
    return 0;
}

static int http_get(const char *url, http_result *res)
{
    memset(res, 0, sizeof *res);
    char host[128], hosthdr[140];
    u16 port;
    const char *path;
    int r = split_url(url, host, sizeof host, &port, &path), n;
    if (r) return r;
    int s = tcp_open(host, port, &res->addr);
    if (s < 0) return s;
    char req[400];
    fmt_snprintf(hosthdr, sizeof hosthdr, ng_strchr(host, ':') ? "[%s]" : "%s", host);
    n = fmt_snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PortalsCore\r\nConnection: close\r\n\r\n", path, hosthdr);
    if ((r = sock_send(s, req, n)) < 0) { sock_close(s); return r; }

    static u8 buf[8192];
    char head[1024];
    int headlen = 0, in_body = 0;
    u64 content_length = ~0ull;
    while ((n = sock_recv(s, buf, sizeof buf)) > 0) {
        int i = 0;
        while (!in_body && i < n) {                       /* headers, until the empty line */
            if (headlen < (int)sizeof head - 1) head[headlen++] = (char)buf[i];
            i++;
            head[headlen] = 0;
            if (headlen >= 4 && !strcmp(head + headlen - 4, "\r\n\r\n")) {
                in_body = 1;
                if (!strncmp(head, "HTTP/1.", 7)) res->status = (int)ng_strtoul(head + 9, NULL, 10);
                for (const char *l = head; l && *l; l = ng_strstr(l, "\r\n") ? ng_strstr(l, "\r\n") + 2 : NULL)
                    if (!strncmp(l, "Content-Length:", 15) || !strncmp(l, "content-length:", 15))
                        content_length = ng_strtoul(l + 15, NULL, 10);
            }
        }
        if (in_body && i < n) {
            if (res->bytes < sizeof res->body - 1) {
                int c = (int)(sizeof res->body - 1 - res->bytes) < n - i ? (int)(sizeof res->body - 1 - res->bytes) : n - i;
                memcpy(res->body + res->bytes, buf + i, (size_t)c);
            }
            res->crc = crc32_update(res->crc, buf + i, n - i);
            res->bytes += (u64)(n - i);
        }
        if (content_length != ~0ull && res->bytes >= content_length) break;
    }
    sock_close(s);
    if (n < 0) return n;
    if (content_length != ~0ull && res->bytes != content_length) return NET_ECONNRESET;
    return 0;
}

/* ---- TCP echo server ---------------------------------------------------------- */
static int echo_serve(u16 port, int count, u64 *total)
{
    int l = sock_socket_af(NET_AF_INET6, SOCK_STREAM, NULL), r;          /* dual stack: IPv4 and IPv6 clients */
    if (l < 0) return l;
    net_sockaddr any = { NET_AF_INET6, port, 0, ip6_any };
    sock_set_v6only(l, 0);
    if ((r = sock_bind_sa(l, &any)) < 0 || (r = sock_listen(l, 4)) < 0) { sock_close(l); return r; }
    kprintf("NETTEST echo ready on port %u\n", port);
    *total = 0;
    static u8 buf[16384];
    for (int c = 0; c < count; c++) {
        int s = sock_accept_sa(l, NULL);
        if (s < 0) { sock_close(l); return s; }
        int n;
        while ((n = sock_recv(s, buf, sizeof buf)) > 0) {
            if ((r = sock_send(s, buf, n)) < 0) break;
            *total += (u64)n;
        }
        sock_close(s);
    }
    sock_close(l);
    return 0;
}

/* ---- loopback: TCP and UDP to 127.0.0.1 inside one thread (non-blocking) ------- */
static int loopback_test(void)
{
    int u1 = sock_socket(SOCK_DGRAM, NULL), u2 = sock_socket(SOCK_DGRAM, NULL);
    sock_bind(u1, 0, 9999);
    sock_sendto(u2, "udp-lo", 6, IP4(127, 0, 0, 1), 9999);
    char b[16] = { 0 };
    sock_set_timeout(u1, 1000, 0);
    int n = sock_recvfrom(u1, b, sizeof b, NULL, NULL);
    sock_close(u1); sock_close(u2);
    if (n != 6 || memcmp(b, "udp-lo", 6)) return 0;

    int l = sock_socket(SOCK_STREAM, NULL), c = sock_socket(SOCK_STREAM, NULL), a = -1;
    sock_bind(l, 0, 9998); sock_listen(l, 1);
    sock_set_nonblock(c, 1);
    sock_connect(c, IP4(127, 0, 0, 1), 9998);
    int ev = SOCK_POLL_READ;
    if (sock_poll(&l, &ev, 1, 1000) == 1) a = sock_accept(l, NULL, NULL);
    ev = SOCK_POLL_WRITE;
    int ok = a >= 0 && sock_poll(&c, &ev, 1, 1000) == 1 && sock_send(c, "tcp-lo", 6) == 6;
    sock_set_timeout(a, 1000, 0);
    ok = ok && sock_recv(a, b, sizeof b) == 6 && !memcmp(b, "tcp-lo", 6);
    sock_close(c); sock_close(l);
    if (a >= 0) sock_close(a);
    return ok;
}

/* ---- the self-test ------------------------------------------------------------ */
static void nettest(const char *args)
{
    char d[160], a[16], b[16], c[16];
    u16 http_port = (u16)ng_strtoul(args, &args, 10);
    u16 dns_port = (u16)ng_strtoul(args, &args, 10);
    while (*args == ' ') args++;
    const char *name = *args ? args : "portals-test.example";
    fails = 0;

    netif *n = NULL;
    for (u64 start = ng_now_ms(); ng_now_ms() - start < 20000 && !(n = net_default_if()); ) net_wait();
    if (!n) { result(0, "dhcp", "no address after 20 s"); return; }
    fmt_snprintf(d, sizeof d, "%s %s address %s gateway %s dns %s", n->name, n->driver, ip_str(n->ip, a), ip_str(n->gw, b), ip_str(n->dns, c));
    result(n->ip == IP4(10, 0, 2, 15), "dhcp", d);

    int best = -1;
    for (int i = 0; i < 3; i++) { int r = net_ping(n->gw, 56, 2000); if (r >= 0 && (best < 0 || r < best)) best = r; }
    fmt_snprintf(d, sizeof d, "%s, best %d ms", ip_str(n->gw, a), best);
    result(best >= 0, "ping", d);

    u32 ip = 0;
    if (dns_port) dns_set_server(n->gw, dns_port);          /* the test's own DNS server on the host */
    int r = dns_resolve(name, &ip, 8000);
    fmt_snprintf(d, sizeof d, "%s -> %s (server %s:%u)", name, r ? "?" : ip_str(ip, a), ip_str(dns_server(), b), dns_port ? dns_port : 53);
    result(r == 0 && ip == n->gw, "dns", d);
    dns_set_server(0, 0);

    http_result want, got;
    char url[200];
    fmt_snprintf(url, sizeof url, "http://%s:%u/test.bin.crc", r == 0 ? name : ip_str(n->gw, a), http_port);
    if (dns_port && r == 0) dns_set_server(n->gw, dns_port);
    int r1 = http_get(url, &want);
    url[strlen(url) - 4] = 0;                                 /* .../test.bin */
    u64 t0 = ng_now_ms();
    int r2 = http_get(url, &got);
    u64 ms = ng_now_ms() - t0;
    dns_set_server(0, 0);
    u32 expect = (u32)ng_strtoul(want.body, NULL, 16);
    fmt_snprintf(d, sizeof d, "%s: %llu bytes, crc32 %08x (expected %08x), %llu ms, %llu KB/s", url, got.bytes, got.crc, expect,
                 ms, ms ? got.bytes / ms : 0);
    result(!r1 && !r2 && got.status == 200 && got.crc == expect && got.bytes > 0, "http", d);

    result(loopback_test(), "loopback", "UDP and TCP to 127.0.0.1");

    u64 total = 0;
    r = echo_serve(7, 1, &total);
    fmt_snprintf(d, sizeof d, "%llu bytes echoed", total);
    result(r == 0 && total > 0, "echo", d);
    kprintf("NETTEST DONE %s\n", fails ? "FAILED" : "OK");
}

/* ---- IPv6 self-test (tests/net/net-test.py: slirp on eth0, its own IPv6 peer on eth1) ---------------- */
#define PEER_HOST "fd01::2"
#define PEER_DNS  "fd01::3"

static netif *if_with_prefix(const char *prefix_text, ip6_ifaddr **stable, ip6_ifaddr **temp, ip6_ifaddr **dhcp)
{
    ip6_addr pfx;
    ip6_parse(prefix_text, &pfx);
    for (netif *n = net_ifs; n; n = n->next) {
        ip6_ifaddr *st = NULL, *tp = NULL, *dh = NULL;
        for (int i = 0; i < IP6_ADDRS; i++) {
            ip6_ifaddr *ia = &n->ip6.addr[i];
            if (ia->state != A6_PREFERRED || !ip6_prefix_match(&ia->addr, &pfx, 64)) continue;
            if (ia->flags & A6F_TEMPORARY) tp = ia;
            else if (ia->flags & A6F_DHCP) dh = ia;
            else if (ia->flags & A6F_AUTOCONF) st = ia;
        }
        if (st) { if (stable) *stable = st; if (temp) *temp = tp; if (dhcp) *dhcp = dh; return n; }
    }
    return NULL;
}

static int ping6_best(const char *text, u32 scope, int tries)
{
    ip6_addr a;
    if (!ip6_parse(text, &a)) return -1;
    int best = -1;
    for (int i = 0; i < tries; i++) { int r = net_ping6(&a, scope, 56, 2000); if (r >= 0 && (best < 0 || r < best)) best = r; }
    return best;
}

/* loopback: UDP and TCP over ::1, and a dual-stack listener taking an IPv4 client (v4-mapped peer) */
static int loopback6_test(char *d, int dlen)
{
    int u1 = sock_socket_af(NET_AF_INET6, SOCK_DGRAM, NULL), u2 = sock_socket_af(NET_AF_INET6, SOCK_DGRAM, NULL);
    net_sockaddr lo = { NET_AF_INET6, 9997, 0, ip6_loopback }, from;
    sock_bind_sa(u1, &lo);
    sock_sendto_sa(u2, "udp6-lo", 7, &lo);
    char b[16] = { 0 };
    sock_set_timeout(u1, 1000, 0);
    int n = sock_recvfrom_sa(u1, b, sizeof b, &from);
    sock_close(u1); sock_close(u2);
    int udp_ok = n == 7 && !memcmp(b, "udp6-lo", 7) && ip6_is_loopback(&from.addr) && from.family == NET_AF_INET6;

    int l = sock_socket_af(NET_AF_INET6, SOCK_STREAM, NULL), c6 = sock_socket_af(NET_AF_INET6, SOCK_STREAM, NULL);
    int c4 = sock_socket(SOCK_STREAM, NULL), a6 = -1, a4 = -1;
    net_sockaddr any = { NET_AF_INET6, 9996, 0, ip6_any }, p6, p4;
    sock_set_v6only(l, 0);
    sock_bind_sa(l, &any); sock_listen(l, 4);
    lo.port = 9996;
    sock_set_nonblock(c6, 1); sock_set_nonblock(c4, 1);
    sock_connect_sa(c6, &lo);
    sock_connect(c4, IP4(127, 0, 0, 1), 9996);
    sock_set_timeout(l, 2000, 0);
    a6 = sock_accept_sa(l, &p6);
    a4 = sock_accept_sa(l, &p4);
    int ev = SOCK_POLL_WRITE;
    int ok = a6 >= 0 && a4 >= 0 && sock_poll(&c6, &ev, 1, 1000) == 1 && sock_send(c6, "tcp6-lo", 7) == 7;
    if (a6 >= 0) sock_set_timeout(a6, 1000, 0);
    ok = ok && sock_recv(a6, b, sizeof b) == 7 && !memcmp(b, "tcp6-lo", 7);
    /* which accepted socket is which: the IPv4 one shows up as ::ffff:127.0.0.1 */
    int mapped = (ip6_is_v4(&p4.addr) && ip6_v4(&p4.addr) == IP4(127, 0, 0, 1)) || (ip6_is_v4(&p6.addr) && ip6_v4(&p6.addr) == IP4(127, 0, 0, 1));
    char x[IP6_STRLEN], y[IP6_STRLEN];
    fmt_snprintf(d, (size_t)dlen, "UDP %s, TCP %s, dual-stack listener peers %s and %s", udp_ok ? "ok" : "FAILED",
                 ok ? "ok" : "FAILED", ip6_str(&p6.addr, x), ip6_str(&p4.addr, y));
    sock_close(c6); sock_close(c4); sock_close(l);
    if (a6 >= 0) sock_close(a6);
    if (a4 >= 0) sock_close(a4);
    return udp_ok && ok && mapped;
}

/* POST n bytes to url; the peer answers with the CRC-32 it received (hex) */
static int http_post(const char *url, const u8 *data, int len, http_result *res)
{
    memset(res, 0, sizeof *res);
    char host[128];
    u16 port;
    const char *path;
    int r = split_url(url, host, sizeof host, &port, &path);
    if (r) return r;
    int s = tcp_open(host, port, &res->addr);
    if (s < 0) return s;
    char req[300];
    int n = fmt_snprintf(req, sizeof req, "POST %s HTTP/1.0\r\nHost: [%s]\r\nContent-Length: %d\r\n\r\n", path, host, len);
    if ((r = sock_send(s, req, n)) < 0 || (r = sock_send(s, data, len)) < 0) { sock_close(s); return r; }
    static char buf[2048];
    int got = 0;
    while (got < (int)sizeof buf - 1 && (n = sock_recv(s, buf + got, (int)sizeof buf - 1 - got)) > 0) got += n;
    sock_close(s);
    buf[got] = 0;
    const char *body = ng_strstr(buf, "\r\n\r\n");
    if (!strncmp(buf, "HTTP/1.", 7)) res->status = (int)ng_strtoul(buf + 9, NULL, 10);
    if (body) { strncpy(res->body, body + 4, sizeof res->body - 1); }
    return res->status ? 0 : NET_ECONNRESET;
}

static void nettest6(const char *args)
{
    char d[200], a[IP6_STRLEN], b[IP6_STRLEN], c[IP6_STRLEN];
    u16 http_port = (u16)ng_strtoul(args, &args, 10);
    u16 dns_port = (u16)ng_strtoul(args, &args, 10);
    int peer = ng_strstr(args, "peer") != NULL, slirp_http = ng_strstr(args, "slirphttp") != NULL;
    fails = 0;

    /* 1. slirp: SLAAC on fd00::/64 (stable-privacy + temporary), router, RDNSS */
    ip6_ifaddr *st = NULL, *tp = NULL, *dh = NULL;
    netif *n = NULL;
    for (u64 t0 = ng_now_ms(); ng_now_ms() - t0 < 25000 && !(n = if_with_prefix("fd00::", &st, &tp, NULL)); ) net_wait();
    if (!n) { result(0, "slaac", "no fd00::/64 address after 25 s"); kprintf("NETTEST DONE FAILED\n"); return; }
    for (u64 t0 = ng_now_ms(); ng_now_ms() - t0 < 5000 && !tp; ) { net_wait(); if_with_prefix("fd00::", &st, &tp, NULL); }
    ip6_addr ll;
    ip6_linklocal(n, &ll);
    fmt_snprintf(d, sizeof d, "%s %s (stable privacy) temporary %s link-local %s", n->name, ip6_str(&st->addr, a),
                 tp ? ip6_str(&tp->addr, b) : "none", ip6_str(&ll, c));
    result(!(st->flags & A6F_EUI64) && tp && memcmp(st->addr.b + 8, ll.b + 8, 8), "slaac", d);
    ip6_router *rt = NULL;
    for (int i = 0; i < IP6_ROUTERS; i++) if (n->ip6.router[i].until > ng_now_ms()) rt = &n->ip6.router[i];
    int rdnss = 0;
    ip6_addr fd3;
    ip6_parse("fd00::3", &fd3);
    for (int i = 0; i < IP6_DNS; i++) if (n->ip6.rdnss[i].until > ng_now_ms() && ip6_eq(&n->ip6.rdnss[i].addr, &fd3)) rdnss = 1;
    fmt_snprintf(d, sizeof d, "default router %s, RDNSS fd00::3 %s", rt ? ip6_str(&rt->addr, a) : "none",
                 rdnss ? "learned" : "not announced (slirp does only if the host has an IPv6 DNS server)");
    result(rt != NULL, "ra", d);

    /* 2. ping6: the host through slirp, and the router's link-local address */
    int best = ping6_best("fd00::2", 0, 3);
    fmt_snprintf(d, sizeof d, "fd00::2, best %d ms", best);
    result(best >= 0, "ping6", d);
    if (rt) {
        best = -1;
        for (int i = 0; i < 3; i++) { int r = net_ping6(&rt->addr, (u32)n->ifindex, 56, 2000); if (r >= 0 && (best < 0 || r < best)) best = r; }
        fmt_snprintf(d, sizeof d, "%s%%%d (link-local), best %d ms", ip6_str(&rt->addr, a), n->ifindex, best);
        result(best >= 0, "ping6-ll", d);
    }

    /* 3. AAAA from the test's DNS server on the host, asked over IPv4 */
    ip6_addr want, got6;
    ip6_parse(PEER_HOST, &want);
    if (dns_port) {
        dns_set_server(IP4(10, 0, 2, 2), dns_port);
        int r = dns_resolve6("portals6-test.example", &got6, 8000);
        fmt_snprintf(d, sizeof d, "portals6-test.example AAAA -> %s (server 10.0.2.2:%u)", r ? "?" : ip6_str(&got6, a), dns_port);
        result(!r && ip6_eq(&got6, &want), "dns-aaaa", d);
        u32 v4 = 0;
        r = dns_resolve("portals6-test.example", &v4, 8000);
        result(r == NET_EHOSTUNREACH, "dns-nodata", "portals6-test.example has no A record: not found");
        dns_set_server(0, 0);
    }

    char ld[160];
    result(loopback6_test(ld, sizeof ld), "loopback6", ld);

    if (slirp_http) {
        http_result want_crc, res;
        char url[120];
        fmt_snprintf(url, sizeof url, "http://[fd00::2]:%u/test.bin.crc", http_port);
        int r1 = http_get(url, &want_crc);
        url[strlen(url) - 4] = 0;
        int r2 = http_get(url, &res);
        u32 expect = (u32)ng_strtoul(want_crc.body, NULL, 16);
        fmt_snprintf(d, sizeof d, "%s: %llu bytes, crc32 %08x (expected %08x)", url, res.bytes, res.crc, expect);
        result(!r1 && !r2 && res.status == 200 && res.crc == expect && res.bytes, "http6-slirp", d);
    }

    if (peer) {
        /* 4. the IPv6 peer (eth1): SLAAC + DHCPv6 address, MTU option, DNS */
        netif *p = NULL;
        st = tp = dh = NULL;
        for (u64 t0 = ng_now_ms(); ng_now_ms() - t0 < 25000 && (!(p = if_with_prefix("fd01::", &st, &tp, &dh)) || !dh); ) net_wait();
        fmt_snprintf(d, sizeof d, "%s %s, DHCPv6 %s (%s), temporary %s", p ? p->name : "-", st ? ip6_str(&st->addr, a) : "none",
                     dh ? ip6_str(&dh->addr, b) : "none", p && dhcp6_state_name(p) ? dhcp6_state_name(p) : "-", tp ? ip6_str(&tp->addr, c) : "none");
        result(p && dh && st, "slaac-dhcp6", d);
        if (!p) { kprintf("NETTEST DONE FAILED\n"); return; }
        fmt_snprintf(d, sizeof d, "%s: link MTU %u from the RA (interface %u)", p->name, p->ip6.mtu, p->mtu);
        result(p->ip6.mtu == 1400, "ra-mtu", d);
        best = ping6_best(PEER_HOST, 0, 3);
        fmt_snprintf(d, sizeof d, PEER_HOST ", best %d ms", best);
        result(best >= 0, "ping6-peer", d);

        ip6_addr dns6;
        ip6_parse(PEER_DNS, &dns6);
        int have = 0;
        for (int i = 0; i < IP6_DNS; i++) if (p->ip6.rdnss[i].until > ng_now_ms() && ip6_eq(&p->ip6.rdnss[i].addr, &dns6)) have = 1;
        dns_set_server6(&dns6, 53);
        int r = dns_resolve6("portals6-test.example", &got6, 8000);
        fmt_snprintf(d, sizeof d, "portals6-test.example AAAA -> %s (server [%s]:53, %s)", r ? "?" : ip6_str(&got6, a),
                     PEER_DNS, have ? "learned from RDNSS/DHCPv6" : "NOT learned");
        result(!r && have && ip6_eq(&got6, &want), "dns6", d);
        ip6_addr order[4];
        int k = dns_lookup("portals-test.example", 0, order, 4, 8000);
        fmt_snprintf(d, sizeof d, "portals-test.example -> %s, %s (RFC 6724: IPv6 first)", k > 0 ? net_addr_str(&order[0], a) : "?",
                     k > 1 ? net_addr_str(&order[1], b) : "-");
        result(k == 2 && ip6_eq(&order[0], &want) && ip6_is_v4(&order[1]), "dns-order", d);

        /* 5. HTTP over IPv6: literal and name, CRC; the MSS the peer saw */
        http_result want_crc, res, mss;
        int r1 = http_get("http://[" PEER_HOST "]/test.bin.crc", &want_crc);
        u64 t0 = ng_now_ms();
        int r2 = http_get("http://[" PEER_HOST "]/test.bin", &res);
        u64 ms = ng_now_ms() - t0;
        u32 expect = (u32)ng_strtoul(want_crc.body, NULL, 16);
        fmt_snprintf(d, sizeof d, "[" PEER_HOST "]/test.bin: %llu bytes, crc32 %08x (expected %08x), %llu ms, %llu KB/s",
                     res.bytes, res.crc, expect, ms, ms ? res.bytes / ms : 0);
        result(!r1 && !r2 && res.status == 200 && res.crc == expect && res.bytes, "http6", d);
        r2 = http_get("http://portals6-test.example/test.bin", &res);
        fmt_snprintf(d, sizeof d, "portals6-test.example/test.bin via %s: %llu bytes, crc32 %08x", ip6_str(&res.addr, a), res.bytes, res.crc);
        result(!r2 && res.crc == expect && ip6_eq(&res.addr, &want), "http6-name", d);
        r = http_get("http://[" PEER_HOST "]/mss", &mss);
        fmt_snprintf(d, sizeof d, "the peer saw MSS %s (link MTU 1400 - 60 = 1340)", r ? "?" : mss.body);
        result(!r && ng_strtoul(mss.body, NULL, 10) == 1340, "mss6", d);

        /* 6. path MTU: the peer answers big segments with "packet too big" (1280) */
        const u32 upn = 256 * 1024;
        u8 *up = kmalloc(upn);
        u32 crc = 0, peer_crc = 0;
        r = NET_ENOMEM;
        if (up) {
            for (u32 i = 0; i < upn; i++) up[i] = (u8)(i * 7 + (i >> 9));
            r = http_post("http://[" PEER_HOST "]/upload", up, (int)upn, &res);
            crc = crc32_update(0, up, (int)upn);
            peer_crc = (u32)ng_strtoul(res.body, NULL, 16);
            kfree(up);
        }
        u32 pm = ip6_path_mtu(&want, 0);
        fmt_snprintf(d, sizeof d, "256 KB upload, crc32 %08x at the peer (sent %08x), path MTU now %u", peer_crc, crc, pm);
        result(!r && peer_crc == crc && pm == 1280, "pmtu", d);

        /* 7. UDP datagram larger than the path MTU: fragmented both ways */
        int u = sock_socket_af(NET_AF_INET6, SOCK_DGRAM, NULL);
        net_sockaddr echo = { NET_AF_INET6, 7, 0, want }, from;
        static u8 dg[1500], back[1600];
        for (int i = 0; i < 1500; i++) dg[i] = (u8)(i ^ 0x5A);
        sock_set_timeout(u, 2000, 0);
        int got = -1;
        for (int tries = 0; tries < 3 && got != 1500; tries++) {
            sock_sendto_sa(u, dg, sizeof dg, &echo);
            got = sock_recvfrom_sa(u, back, sizeof back, &from);
        }
        sock_close(u);
        fmt_snprintf(d, sizeof d, "1500-byte datagram to the peer's echo port and back: %d bytes%s", got,
                     got == 1500 && !memcmp(dg, back, 1500) ? ", intact" : "");
        result(got == 1500 && !memcmp(dg, back, 1500), "udp6-frag", d);
        dns_set_server6(NULL, 0);
    }
    kprintf("NETTEST DONE %s\n", fails ? "FAILED" : "OK");
}

/* ---- shell commands ------------------------------------------------------------ */
static const char *a6_state(int s) { return s == A6_TENTATIVE ? "tentative" : s == A6_PREFERRED ? "preferred" : s == A6_DEPRECATED ? "deprecated" : "duplicate"; }

static void lifetime(char *out, int n, u64 until, u64 now)
{
    if (until == IP6_FOREVER) fmt_snprintf(out, (size_t)n, "forever");
    else fmt_snprintf(out, (size_t)n, "%llus", until > now ? (until - now) / 1000 : 0);
}

static void cmd_net(const char *args)
{
    char a[IP6_STRLEN], b[16], c[16], e[IP6_STRLEN], l1[24], l2[24];
    u64 now = ng_now_ms();
    for (netif *n = net_ifs; n; n = n->next) {
        int bits = 0;
        for (u32 x = n->mask; x; x <<= 1) bits++;
        kprintf("%-5s %-18s %02x:%02x:%02x:%02x:%02x:%02x  %s/%d gw %s dns %s  rx %u tx %u drop %u/%u\n",
                n->name, n->driver, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5],
                ip_str(n->ip, a), bits, ip_str(n->gw, b), ip_str(n->dns, c), n->rx_packets, n->tx_packets,
                n->rx_dropped, n->tx_dropped);
        ip6_if *v = &n->ip6;
        if (!v->up) continue;
        if (v->disabled) kprintf("      IPv6 off (duplicate link-local address)\n");
        for (int i = 0; i < IP6_ADDRS; i++) {
            ip6_ifaddr *ia = &v->addr[i];
            if (ia->state == A6_FREE) continue;
            const char *kind = (ia->flags & A6F_LINKLOCAL) ? "link-local" : (ia->flags & A6F_TEMPORARY) ? "temporary" :
                               (ia->flags & A6F_DHCP) ? "dhcpv6" : (ia->flags & A6F_AUTOCONF) ? ((ia->flags & A6F_EUI64) ? "slaac eui-64" : "slaac stable") : "static";
            lifetime(l1, sizeof l1, ia->pref_until, now);
            lifetime(l2, sizeof l2, ia->valid_until, now);
            kprintf("      inet6 %s/%u %s %s (preferred %s, valid %s)\n", ip6_str(&ia->addr, a), ia->plen, kind, a6_state(ia->state), l1, l2);
        }
        for (int i = 0; i < IP6_ROUTERS; i++)
            if (v->router[i].until > now) {
                lifetime(l1, sizeof l1, v->router[i].until, now);
                kprintf("      router %s%%%d preference %d, %s\n", ip6_str(&v->router[i].addr, a), n->ifindex, v->router[i].pref, l1);
            }
        for (int i = 0; i < IP6_PREFIXES; i++)
            if (v->prefix[i].until > now) { lifetime(l1, sizeof l1, v->prefix[i].until, now); kprintf("      on-link %s/%u, %s\n", ip6_str(&v->prefix[i].prefix, a), v->prefix[i].plen, l1); }
        for (int i = 0; i < IP6_DNS; i++) {
            if (v->rdnss[i].until > now) kprintf("      dns6 %s\n", ip6_str(&v->rdnss[i].addr, a));
            if (v->dnssl[i].until > now) kprintf("      search %s\n", v->dnssl[i].name);
        }
        if (!(n->flags & NETIF_NOARP))
            kprintf("      mtu6 %u, hop limit %u, reachable %u ms%s%s\n", v->mtu ? v->mtu : n->mtu, v->hop_limit, v->reachable,
                    dhcp6_state_name(n) ? ", dhcpv6 " : "", dhcp6_state_name(n) ? dhcp6_state_name(n) : "");
    }
    ip6_addr ds[4];
    int nd = dns_servers(ds, 4);
    for (int i = 0; i < nd; i++) kprintf("dns server %s port %u\n", net_addr_str(&ds[i], a), dns_server_port());
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next)
        kprintf("tcp %s%s%s:%u -> %s%s%s:%u %s\n", ip6_is_v4(&t->lip) ? "" : "[", net_addr_str(&t->lip, a), ip6_is_v4(&t->lip) ? "" : "]", t->lport,
                ip6_is_v4(&t->rip) ? "" : "[", net_addr_str(&t->rip, e), ip6_is_v4(&t->rip) ? "" : "]", t->rport, tcp_state_names[t->state]);
    if (args && ng_strstr(args, "-a"))
        for (int i = 0; i < ND_ENTRIES; i++)
            if (nd_cache[i].state)
                kprintf("neighbour %s on %s: %02x:%02x:%02x:%02x:%02x:%02x %s%s\n", ip6_str(&nd_cache[i].ip, a), nd_cache[i].nif->name,
                        nd_cache[i].mac[0], nd_cache[i].mac[1], nd_cache[i].mac[2], nd_cache[i].mac[3], nd_cache[i].mac[4], nd_cache[i].mac[5],
                        nd_state_names[nd_cache[i].state], nd_cache[i].router ? " router" : "");
}

static void cmd_ping(const char *args, int family)
{
    char host[128], a[IP6_STRLEN];
    while (*args == ' ') args++;
    while (*args == '-') {
        if (args[1] == '4') family = 4;
        if (args[1] == '6') family = 6;
        while (*args && *args != ' ') args++;
        while (*args == ' ') args++;
    }
    int i = 0;
    while (args[i] && args[i] != ' ' && i < 127) { host[i] = args[i]; i++; }
    host[i] = 0;
    int count = args[i] ? (int)ng_strtoul(args + i, NULL, 10) : 4;
    ip6_addr dst;
    u32 scope = 0;
    int r = ip6_parse_scoped(host, &dst, &scope) ? 1 : dns_lookup(host, family, &dst, 1, 5000);
    if (r == 1 && family == 4 && !ip6_is_v4(&dst)) r = NET_EAFNOSUPPORT;
    if (r < 0) { kprintf("ping: cannot find %s (%d)\n", host, r); return; }
    if (!ip6_is_v4(&dst) && (ip6_is_ll(&dst) || ip6_is_mcast(&dst)) && !scope) {
        netif *d = NULL;
        for (netif *n = net_ifs; n && !d; n = n->next) if (!(n->flags & NETIF_NOARP) && n->ip6.up) d = n;
        if (d) scope = (u32)d->ifindex;
    }
    net_addr_str(&dst, a);
    for (int k = 0; k < count; k++) {
        r = net_ping_addr(&dst, scope, 56, 2000);
        if (r >= 0) kprintf("reply from %s: time=%d ms\n", a, r);
        else kprintf("no reply from %s (%d%s)\n", a, r, r == NET_EHOSTUNREACH ? ": unreachable" : "");
        if (k + 1 < count) for (u64 t = ng_now_ms(); ng_now_ms() - t < 1000; ) net_wait();
    }
}

int net_shell(const char *cmd, const char *args)
{
    char a[IP6_STRLEN];
    if (!strcmp(cmd, "net") || !strcmp(cmd, "ipconfig") || !strcmp(cmd, "ifconfig")) { cmd_net(args); return 1; }
    if (!strcmp(cmd, "nettest")) { nettest(args); return 1; }
    if (!strcmp(cmd, "nettest6")) { nettest6(args); return 1; }
    if (!strcmp(cmd, "ping")) { cmd_ping(args, 0); return 1; }
    if (!strcmp(cmd, "ping6")) { cmd_ping(args, 6); return 1; }
    if (!strcmp(cmd, "nslookup")) {
        ip6_addr res[8];
        int n = dns_lookup(args, 0, res, 8, 5000);
        if (n < 0) kprintf("%s: not found (%d)\n", args, n);
        for (int i = 0; i < n; i++) kprintf("%s: %s\n", args, net_addr_str(&res[i], a));
        return 1;
    }
    if (!strcmp(cmd, "dns")) {
        char host[IP6_STRLEN + 8];
        int i = 0;
        while (*args == ' ') args++;
        while (args[i] && args[i] != ' ' && i < (int)sizeof host - 1) { host[i] = args[i]; i++; }
        host[i] = 0;
        ip6_addr srv;
        if (!strcmp(host, "off")) dns_set_server6(NULL, 0);
        else if (host[0] && net_addr_parse(host, &srv)) dns_set_server6(&srv, (u16)ng_strtoul(args + i, NULL, 10));
        else if (host[0]) { kprintf("dns: %s is not an address\n", host); return 1; }
        ip6_addr ds[4];
        int n = dns_servers(ds, 4);
        if (!n) kprintf("dns: no server\n");
        for (int k = 0; k < n; k++) kprintf("dns server %s port %u\n", net_addr_str(&ds[k], a), dns_server_port());
        return 1;
    }
    if (!strcmp(cmd, "wget")) {
        http_result res;
        u64 t0 = ng_now_ms();
        int r = http_get(args, &res);
        u64 ms = ng_now_ms() - t0;
        if (r) kprintf("wget: failed (%d)\n", r);
        else kprintf("HTTP %d from %s, %llu bytes, crc32 %08x, %llu ms\n", res.status, net_addr_str(&res.addr, a), res.bytes, res.crc, ms);
        return 1;
    }
    if (!strcmp(cmd, "echod")) {
        const char *end;
        u16 port = (u16)ng_strtoul(args, &end, 10);
        int count = (int)ng_strtoul(end, NULL, 10);
        u64 total;
        int r = echo_serve(port ? port : 7, count ? count : 1, &total);
        kprintf("echod: %llu bytes echoed (%d)\n", total, r);
        return 1;
    }
    return 0;
}
