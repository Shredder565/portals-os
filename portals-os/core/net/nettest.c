/*
 * nettest.c - network commands for the kernel shell, and the self-test
 * that tests/net/net-test.py runs in QEMU:
 *
 *   net                         interfaces, addresses, counters, TCP connections
 *   ping <host> [count]         ICMP echo
 *   nslookup <name>             DNS A record
 *   wget <http://host[:port]/path>   HTTP/1.1 GET: size, CRC-32, speed
 *   echod [port] [count]        TCP echo server (default port 7, 1 connection)
 *   nettest <http-port> [dns-port] [name]   the whole test, "NETTEST PASS/FAIL" lines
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
typedef struct { u32 crc; u64 bytes; int status; char body[64]; } http_result;

static int http_get(const char *url, http_result *res)
{
    memset(res, 0, sizeof *res);
    if (strncmp(url, "http://", 7)) return NET_EINVAL;
    char host[128];
    const char *h = url + 7, *path = ng_strchr(h, '/');
    if (!path) path = "/";
    int hl = (int)((*path == '/' && path > h ? path : h + strlen(h)) - h);
    if (hl <= 0 || hl >= (int)sizeof host) return NET_EINVAL;
    memcpy(host, h, (size_t)hl);
    host[hl] = 0;
    u16 port = 80;
    char *colon = (char *)ng_strchr(host, ':');
    if (colon) { *colon = 0; port = (u16)ng_strtoul(colon + 1, NULL, 10); }
    u32 ip;
    int r = dns_resolve(host, &ip, 5000);
    if (r) return r;
    int s = sock_socket(SOCK_STREAM, NULL);
    if (s < 0) return s;
    sock_set_timeout(s, 10000, 10000);
    if ((r = sock_connect(s, ip, port)) < 0) { sock_close(s); return r; }
    char req[300];
    int n = fmt_snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PortalsCore\r\nConnection: close\r\n\r\n", path, host);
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
    int l = sock_socket(SOCK_STREAM, NULL), r;
    if (l < 0) return l;
    if ((r = sock_bind(l, 0, port)) < 0 || (r = sock_listen(l, 4)) < 0) { sock_close(l); return r; }
    kprintf("NETTEST echo ready on port %u\n", port);
    *total = 0;
    static u8 buf[16384];
    for (int c = 0; c < count; c++) {
        u32 ip; u16 rport;
        int s = sock_accept(l, &ip, &rport);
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

/* ---- shell commands ------------------------------------------------------------ */
static void cmd_net(void)
{
    char a[16], b[16], c[16], e[16];
    for (netif *n = net_ifs; n; n = n->next) {
        int bits = 0;
        for (u32 x = n->mask; x; x <<= 1) bits++;
        kprintf("%-5s %-18s %02x:%02x:%02x:%02x:%02x:%02x  %s/%d gw %s dns %s  rx %u tx %u drop %u/%u\n",
                n->name, n->driver, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5],
                ip_str(n->ip, a), bits, ip_str(n->gw, b), ip_str(n->dns, c), n->rx_packets, n->tx_packets,
                n->rx_dropped, n->tx_dropped);
    }
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next)
        kprintf("tcp %s:%u -> %s:%u %s\n", ip_str(t->lip, a), t->lport, ip_str(t->rip, e), t->rport, tcp_state_names[t->state]);
}

int net_shell(const char *cmd, const char *args)
{
    char a[16];
    if (!strcmp(cmd, "net") || !strcmp(cmd, "ipconfig") || !strcmp(cmd, "ifconfig")) { cmd_net(); return 1; }
    if (!strcmp(cmd, "nettest")) { nettest(args); return 1; }
    if (!strcmp(cmd, "ping")) {
        char host[128];
        int i = 0;
        while (args[i] && args[i] != ' ' && i < 127) { host[i] = args[i]; i++; }
        host[i] = 0;
        int count = args[i] ? (int)ng_strtoul(args + i, NULL, 10) : 4;
        u32 ip;
        int r = dns_resolve(host, &ip, 5000);
        if (r) { kprintf("ping: cannot find %s (%d)\n", host, r); return 1; }
        for (int k = 0; k < count; k++) {
            r = net_ping(ip, 56, 2000);
            if (r >= 0) kprintf("reply from %s: time=%d ms\n", ip_str(ip, a), r);
            else kprintf("no reply from %s (%d)\n", ip_str(ip, a), r);
            if (k + 1 < count) for (u64 t = ng_now_ms(); ng_now_ms() - t < 1000; ) net_wait();
        }
        return 1;
    }
    if (!strcmp(cmd, "nslookup")) {
        u32 ip;
        int r = dns_resolve(args, &ip, 5000);
        if (r) kprintf("%s: not found (%d)\n", args, r); else kprintf("%s: %s\n", args, ip_str(ip, a));
        return 1;
    }
    if (!strcmp(cmd, "wget")) {
        http_result res;
        u64 t0 = ng_now_ms();
        int r = http_get(args, &res);
        u64 ms = ng_now_ms() - t0;
        if (r) kprintf("wget: failed (%d)\n", r);
        else kprintf("HTTP %d, %llu bytes, crc32 %08x, %llu ms\n", res.status, res.bytes, res.crc, ms);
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
