/*
 * dns.c - DNS resolver for A records (RFC 1035), with a small cache.
 *
 * One question per query, sent over UDP to the DHCP-provided server (or
 * the one set with dns_set_server); asked again after 1, 2, 4 s. Answers
 * may use name compression and CNAME chains: we take the first A record.
 * (dns_set_server can also pick another port, for tests.)
 * Up to 32 answers are cached for their TTL (at least 5 s, at most a day).
 */
#include "net.h"

#define CACHE 32
static struct { char name[64]; u32 ip; u64 expires; } cache[CACHE];
static u32 server_override;
static u16 server_port = 53;

void dns_set_server(u32 ip, u16 port) { server_override = ip; server_port = port ? port : 53; }


u32 dns_server(void)
{
    if (server_override) return server_override;
    netif *n = net_default_if();
    return n ? n->dns : 0;
}

/* ---- message format ------------------------------------------------------ */
int dns_build_query(u8 *m, u16 id, const char *name)
{
    put16(m, id);
    put16(m + 2, 0x0100);                               /* standard query, recursion desired */
    put16(m + 4, 1); put16(m + 6, 0); put16(m + 8, 0); put16(m + 10, 0);
    int o = 12;
    while (*name) {                                     /* "www.example.com" -> 3www7example3com0 */
        const char *dot = ng_strchr(name, '.');
        int n = dot ? (int)(dot - name) : (int)strlen(name);
        if (n < 1 || n > 63 || o + n + 6 > 300) return -1;
        m[o++] = (u8)n;
        memcpy(m + o, name, (size_t)n);
        o += n;
        name += n;
        if (*name == '.') name++;
    }
    m[o++] = 0;
    put16(m + o, 1); put16(m + o + 2, 1);               /* type A, class IN */
    return o + 4;
}

/* Skip an encoded name (labels or a compression pointer); -1 if malformed. */
static int skip_name(const u8 *m, int len, int o)
{
    while (o < len) {
        u8 n = m[o];
        if (n == 0) return o + 1;
        if ((n & 0xC0) == 0xC0) return o + 2 <= len ? o + 2 : -1;
        if (n & 0xC0) return -1;
        o += 1 + n;
    }
    return -1;
}

/* Returns 0 with *ip set, NET_EHOSTUNREACH if the name does not exist or
 * has no A record, -1 if the message is not the answer we wait for. */
int dns_parse_answer(const u8 *m, int len, u16 id, u32 *ip, u32 *ttl)
{
    if (len < 12 || get16(m) != id || !(m[2] & 0x80)) return -1;
    if ((m[3] & 15) == 3) return NET_EHOSTUNREACH;      /* NXDOMAIN */
    if (m[3] & 15) return NET_EHOSTUNREACH;             /* other server errors */
    int qd = get16(m + 4), an = get16(m + 6), o = 12;
    for (int i = 0; i < qd; i++) {
        o = skip_name(m, len, o);
        if (o < 0 || o + 4 > len) return -1;
        o += 4;
    }
    for (int i = 0; i < an; i++) {
        o = skip_name(m, len, o);
        if (o < 0 || o + 10 > len) return -1;
        int type = get16(m + o), cls = get16(m + o + 2), rdlen = get16(m + o + 8);
        u32 t = get32(m + o + 4);
        o += 10;
        if (o + rdlen > len) return -1;
        if (type == 1 && cls == 1 && rdlen == 4) {
            *ip = get32(m + o);
            if (ttl) *ttl = t;
            return 0;
        }
        o += rdlen;                                     /* CNAME etc.: the A record follows */
    }
    return NET_EHOSTUNREACH;
}

/* ---- the resolver ---------------------------------------------------------- */
int dns_resolve(const char *name, u32 *ip, int timeout_ms)
{
    if (ip_parse(name, ip)) return 0;
    if (!ng_stricmp(name, "localhost")) { *ip = IP4(127, 0, 0, 1); return 0; }
    if (strlen(name) >= sizeof cache[0].name) return NET_EINVAL;
    u64 now = ng_now_ms();
    for (int i = 0; i < CACHE; i++)
        if (cache[i].expires > now && !ng_stricmp(cache[i].name, name)) { *ip = cache[i].ip; return 0; }
    u32 server = dns_server();
    if (!server) return NET_ENETUNREACH;

    udp_pcb *u = udp_new();
    if (!u) return NET_ENOMEM;
    u8 m[512];
    u16 id = (u16)ng_random();
    int qlen = dns_build_query(m, id, name), r = NET_ETIMEDOUT;
    if (qlen < 0) { udp_free(u); return NET_EINVAL; }
    u64 start = ng_now_ms();
    for (int attempt = 0; r == NET_ETIMEDOUT && ng_now_ms() - start < (u64)timeout_ms; attempt++) {
        dns_build_query(m, id, name);
        if (udp_sendto(u, m, qlen, server, server_port) < 0) { net_wait(); continue; }
        u64 until = ng_now_ms() + (1000u << (attempt < 3 ? attempt : 3));
        while (r == NET_ETIMEDOUT && ng_now_ms() < until && ng_now_ms() - start < (u64)timeout_ms) {
            u32 src; u16 sport; u32 ttl = 0;
            int n = udp_recvfrom(u, m, sizeof m, &src, &sport);
            if (n == NET_EAGAIN) { net_wait(); continue; }
            if (n < 0 || src != server || sport != server_port) continue;
            int p = dns_parse_answer(m, n, id, ip, &ttl);
            if (p == -1) continue;
            r = p;
            if (!r) {                                   /* cache it (replace the oldest) */
                int k = 0;
                for (int i = 1; i < CACHE; i++) if (cache[i].expires < cache[k].expires) k = i;
                strcpy(cache[k].name, name);
                cache[k].ip = *ip;
                ttl = ttl < 5 ? 5 : ttl > 86400 ? 86400 : ttl;
                cache[k].expires = ng_now_ms() + (u64)ttl * 1000;
            }
        }
    }
    udp_free(u);
    return r;
}
