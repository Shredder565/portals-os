/*
 * dns.c - DNS resolver for A and AAAA records (RFC 1035, RFC 3596), with
 * a small cache.
 *
 * Servers: the one set with dns_set_server/dns_set_server6 (any family,
 * any port: tests use that), else the DHCPv4 one, the RDNSS ones from
 * router advertisements and the DHCPv6 ones, in that order. Each query is
 * asked again after 1, 2, 4 s, moving to the next server each time.
 * A lookup for both families sends the A and AAAA questions at once and
 * sorts the answers by RFC 6724 (net_sort_dest): IPv6 first when we have
 * a usable source address of the right scope for it. Answers may use name
 * compression and CNAME chains. Up to 32 record sets are cached for their
 * TTL (at least 5 s, at most a day; "no such record" for 30 s); the cache
 * is emptied when the server changes. Names without a dot are tried with
 * the DNSSL / DHCPv6 search domains first.
 */
#include "net.h"

#define CACHE 32
#define PER_SET 8
static struct { char name[64]; u16 type; u8 n; ip6_addr a[PER_SET]; u64 expires; } cache[CACHE];
static ip6_addr server_override;
static int have_override;
static u16 server_port = 53;

void dns_flush(void) { memset(cache, 0, sizeof cache); }

void dns_set_server6(const ip6_addr *a, u16 port)
{
    have_override = a && !ip6_unspec(a);
    if (have_override) server_override = *a;
    server_port = port ? port : 53;
    dns_flush();
}

void dns_set_server(u32 ip, u16 port)
{
    ip6_addr a = ip6_from_v4(ip);
    dns_set_server6(ip ? &a : NULL, port);
}

u16 dns_server_port(void) { return server_port; }

int dns_servers(ip6_addr *out, int max)
{
    int n = 0;
    u64 now = ng_now_ms();
    if (have_override && n < max) out[n++] = server_override;
    if (have_override) return n;
    netif *d = net_default_if();
    if (d && d->dns && n < max) out[n++] = ip6_from_v4(d->dns);
    for (netif *f = net_ifs; f; f = f->next)
        for (int i = 0; i < IP6_DNS && n < max; i++)
            if (f->ip6.rdnss[i].until > now) {
                int dup = 0;
                for (int k = 0; k < n; k++) if (ip6_eq(&out[k], &f->ip6.rdnss[i].addr)) dup = 1;
                if (!dup) out[n++] = f->ip6.rdnss[i].addr;
            }
    return n;
}

u32 dns_server(void)
{
    ip6_addr s[4];
    int n = dns_servers(s, 4);
    for (int i = 0; i < n; i++) if (ip6_is_v4(&s[i])) return ip6_v4(&s[i]);
    return 0;
}

/* ---- message format ------------------------------------------------------ */
int dns_build_query_type(u8 *m, u16 id, const char *name, u16 qtype)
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
    put16(m + o, qtype); put16(m + o + 2, 1);           /* class IN */
    return o + 4;
}

int dns_build_query(u8 *m, u16 id, const char *name) { return dns_build_query_type(m, id, name, DNS_A); }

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

/* Every A (qtype 1, as v4-mapped) or AAAA (28) record of the answer section:
 * 0 with *count set (0: the name exists, but not this record), NET_EHOSTUNREACH
 * for NXDOMAIN or a server error, -1 if it is not the answer we wait for. */
int dns_parse_answers(const u8 *m, int len, u16 id, u16 qtype, ip6_addr *out, int max, int *count, u32 *ttl)
{
    *count = 0;
    if (len < 12 || get16(m) != id || !(m[2] & 0x80)) return -1;
    if (m[3] & 15) return NET_EHOSTUNREACH;             /* NXDOMAIN (3) and other server errors */
    int qd = get16(m + 4), an = get16(m + 6), o = 12;
    for (int i = 0; i < qd; i++) {
        o = skip_name(m, len, o);
        if (o < 0 || o + 4 > len) return -1;
        if (get16(m + o) != qtype) return -1;           /* an answer to the other question */
        o += 4;
    }
    u32 best_ttl = 0xFFFFFFFF;
    for (int i = 0; i < an; i++) {
        o = skip_name(m, len, o);
        if (o < 0 || o + 10 > len) return -1;
        int type = get16(m + o), cls = get16(m + o + 2), rdlen = get16(m + o + 8);
        u32 t = get32(m + o + 4);
        o += 10;
        if (o + rdlen > len) return -1;
        if (type == qtype && cls == 1 && *count < max && rdlen == (qtype == DNS_A ? 4 : 16)) {
            if (qtype == DNS_A) out[*count] = ip6_from_v4(get32(m + o));
            else memcpy(out[*count].b, m + o, 16);
            (*count)++;
            if (t < best_ttl) best_ttl = t;
        }
        o += rdlen;                                     /* CNAME etc.: the records follow */
    }
    if (ttl) *ttl = *count ? best_ttl : 30;
    return 0;
}

int dns_parse_answer(const u8 *m, int len, u16 id, u32 *ip, u32 *ttl)
{
    ip6_addr a;
    int n, r = dns_parse_answers(m, len, id, DNS_A, &a, 1, &n, ttl);
    if (r) return r;
    if (!n) return NET_EHOSTUNREACH;
    *ip = ip6_v4(&a);
    return 0;
}

/* ---- the resolver ---------------------------------------------------------- */
static int cache_get(const char *name, u16 type, ip6_addr *out, int max, int *n)
{
    u64 now = ng_now_ms();
    for (int i = 0; i < CACHE; i++)
        if (cache[i].expires > now && cache[i].type == type && !ng_stricmp(cache[i].name, name)) {
            *n = cache[i].n < max ? cache[i].n : max;
            memcpy(out, cache[i].a, sizeof(ip6_addr) * (size_t)*n);
            return 1;
        }
    return 0;
}

static void cache_put(const char *name, u16 type, const ip6_addr *a, int n, u32 ttl)
{
    if (strlen(name) >= sizeof cache[0].name) return;
    int k = 0;
    for (int i = 1; i < CACHE; i++) if (cache[i].expires < cache[k].expires) k = i;   /* the oldest */
    strcpy(cache[k].name, name);
    cache[k].type = type;
    cache[k].n = (u8)(n < PER_SET ? n : PER_SET);
    memcpy(cache[k].a, a, sizeof(ip6_addr) * cache[k].n);
    ttl = ttl < 5 ? 5 : ttl > 86400 ? 86400 : ttl;
    cache[k].expires = ng_now_ms() + (u64)ttl * 1000;
}

/* Ask for one name: A and/or AAAA at once. Returns the number of addresses or an error. */
static int query(const char *name, int family, ip6_addr *out, int max, int timeout_ms)
{
    u16 types[2];
    int nt = 0, n = 0;
    if (family != 6) types[nt++] = DNS_A;
    if (family != 4) types[nt++] = DNS_AAAA;
    int done[2] = { 0, 0 }, found[2] = { 0, 0 };
    ip6_addr got[2][PER_SET];
    for (int t = 0; t < nt; t++) if (cache_get(name, types[t], got[t], PER_SET, &found[t])) done[t] = 1;
    ip6_addr servers[6];
    int ns = dns_servers(servers, 6);
    int r = 0;
    if ((!done[0] || (nt > 1 && !done[1])) && !ns) r = NET_ENETUNREACH;
    if (!r && (!done[0] || (nt > 1 && !done[1]))) {
        udp_pcb *u = udp_new();
        if (!u) return NET_ENOMEM;
        u->fam = NET_FAM_V4 | NET_FAM_V6;
        u16 ids[2] = { (u16)ng_random(), (u16)(ng_random() ^ 0x5A5A) };
        u8 m[512];
        u64 start = ng_now_ms();
        r = NET_ETIMEDOUT;
        int nx = 0;
        for (int attempt = 0; ng_now_ms() - start < (u64)timeout_ms; attempt++) {
            const ip6_addr *srv = &servers[attempt % ns];
            for (int t = 0; t < nt; t++) {
                if (done[t]) continue;
                int qlen = dns_build_query_type(m, ids[t], name, types[t]);
                if (qlen < 0) { udp_free(u); return NET_EINVAL; }
                udp_sendto6(u, m, qlen, srv, server_port, 0);
            }
            u64 until_ms = ng_now_ms() + (1000u << (attempt < 3 ? attempt : 3));
            while ((!done[0] || (nt > 1 && !done[1])) && ng_now_ms() < until_ms && ng_now_ms() - start < (u64)timeout_ms) {
                ip6_addr src; u16 sport; u32 ttl = 0;
                int len = udp_recvfrom6(u, m, sizeof m, &src, &sport, NULL);
                if (len == NET_EAGAIN) { net_wait(); continue; }
                if (len < 0 || sport != server_port) continue;
                int from_server = 0;
                for (int k = 0; k < ns; k++) if (ip6_eq(&src, &servers[k])) from_server = 1;
                if (!from_server) continue;
                for (int t = 0; t < nt; t++) {
                    if (done[t]) continue;
                    int p = dns_parse_answers(m, len, ids[t], types[t], got[t], PER_SET, &found[t], &ttl);
                    if (p == -1) continue;
                    done[t] = 1;
                    if (p == NET_EHOSTUNREACH) { nx = 1; found[t] = 0; }   /* NXDOMAIN: no other type either */
                    else cache_put(name, types[t], got[t], found[t], ttl);
                }
                if (nx) break;
            }
            if (nx || (done[0] && (nt < 2 || done[1]))) break;
        }
        udp_free(u);
        if (nx) return NET_EHOSTUNREACH;
        r = 0;
        for (int t = 0; t < nt; t++) if (!done[t]) r = NET_ETIMEDOUT;
        if (r && !found[0] && (nt < 2 || !found[1])) return r;
    }
    if (r == NET_ENETUNREACH) return r;
    for (int t = 0; t < nt; t++)
        for (int i = 0; i < found[t] && n < max; i++) out[n++] = got[t][i];
    if (!n) return NET_EHOSTUNREACH;
    NET_LOCK();
    net_sort_dest(out, n);
    NET_UNLOCK();
    return n;
}

int dns_lookup(const char *name, int family, ip6_addr *out, int max, int timeout_ms)
{
    if (max < 1) return NET_EINVAL;
    ip6_addr a;
    u32 scope;
    if (net_addr_parse(name, &a) || ip6_parse_scoped(name, &a, &scope)) {      /* a literal */
        if ((family == 4 && !ip6_is_v4(&a)) || (family == 6 && ip6_is_v4(&a))) return NET_EAFNOSUPPORT;
        out[0] = a;
        return 1;
    }
    if (!ng_stricmp(name, "localhost")) {
        int n = 0;
        if (family != 4) out[n++] = ip6_loopback;
        if (family != 6 && n < max) out[n++] = ip6_from_v4(IP4(127, 0, 0, 1));
        return n;
    }
    if (!*name || strlen(name) >= sizeof cache[0].name) return NET_EINVAL;
    if (!ng_strchr(name, '.')) {                                               /* search domains first */
        u64 now = ng_now_ms();
        for (netif *f = net_ifs; f; f = f->next)
            for (int i = 0; i < IP6_DNS; i++) {
                if (f->ip6.dnssl[i].until <= now) continue;
                char full[64];
                if (fmt_snprintf(full, sizeof full, "%s.%s", name, f->ip6.dnssl[i].name) >= (int)sizeof full) continue;
                int r = query(full, family, out, max, timeout_ms);
                if (r > 0) return r;
            }
    }
    return query(name, family, out, max, timeout_ms);
}

int dns_resolve(const char *name, u32 *ip, int timeout_ms)
{
    ip6_addr a;
    int r = dns_lookup(name, 4, &a, 1, timeout_ms);
    if (r < 0) return r == NET_EAFNOSUPPORT ? NET_EHOSTUNREACH : r;
    *ip = ip6_v4(&a);
    return 0;
}

int dns_resolve6(const char *name, ip6_addr *ip, int timeout_ms)
{
    int r = dns_lookup(name, 6, ip, 1, timeout_ms);
    return r < 0 ? (r == NET_EAFNOSUPPORT ? NET_EHOSTUNREACH : r) : 0;
}
