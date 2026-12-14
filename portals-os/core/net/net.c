/*
 * net.c - the stack's core: interfaces, the loopback device, polling,
 * timers, checksums and address text (IPv4 and IPv6).
 */
#include "net.h"

netif *net_ifs;
int net_local_shortcut = 1;
int net_ip6_enabled = 1;

const ip6_addr ip6_any = { { 0 } };
const ip6_addr ip6_loopback = { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } };
const ip6_addr ip6_all_nodes = { { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } };
const ip6_addr ip6_all_routers = { { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 } };

/* ---- checksums and address text ----------------------------------------- */
u32 csum_add(u32 sum, const void *data, size_t len)
{
    const u8 *p = data;
    u64 s = sum;
    for (; len > 1; p += 2, len -= 2) s += (u32)(p[0] << 8 | p[1]);
    if (len) s += (u32)p[0] << 8;
    while (s >> 32) s = (s & 0xFFFFFFFF) + (s >> 32);
    return (u32)s;
}

u16 csum_fold(u32 sum)
{
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)~sum;
}

u32 csum_pseudo(u32 src, u32 dst, u8 proto, u16 len)
{
    u8 ph[12];
    put32(ph, src); put32(ph + 4, dst);
    ph[8] = 0; ph[9] = proto; put16(ph + 10, len);
    return csum_add(0, ph, 12);
}

char *ip_str(u32 ip, char *buf)
{
    fmt_snprintf(buf, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return buf;
}

int ip_parse(const char *s, u32 *ip)
{
    u32 v = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return 0;
        u32 n = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 4) { n = n * 10 + (u32)(*s++ - '0'); digits++; }
        if (n > 255) return 0;
        v = v << 8 | n;
        if (part < 3 && *s++ != '.') return 0;
    }
    if (*s) return 0;
    *ip = v;
    return 1;
}

u32 csum_pseudo6(const ip6_addr *src, const ip6_addr *dst, u32 len, u8 proto)
{
    u8 ph[8] = { 0 };
    put32(ph, len);
    ph[7] = proto;
    return csum_add(csum_add(csum_add(0, src->b, 16), dst->b, 16), ph, 8);
}

/* ---- IPv6 address text (RFC 4291 2.2, RFC 5952) -------------------------- */
int ip6_scope(const ip6_addr *a)
{
    if (ip6_is_mcast(a)) return a->b[1] & 15;
    if (ip6_is_v4(a)) {                                  /* RFC 6724 3.2 */
        u32 v = ip6_v4(a);
        return ((v >> 24) == 127 || (v >> 16) == 0xA9FE) ? 2 : 14;
    }
    if (ip6_is_ll(a) || ip6_is_loopback(a)) return 2;
    if (a->b[0] == 0xFE && (a->b[1] & 0xC0) == 0xC0) return 5;   /* deprecated site-local */
    return 14;
}

int ip6_prefix_match(const ip6_addr *a, const ip6_addr *b, int bits)
{
    int i = 0;
    for (; bits >= 8; bits -= 8, i++) if (a->b[i] != b->b[i]) return 0;
    return !bits || !((a->b[i] ^ b->b[i]) & (u8)(0xFF << (8 - bits)));
}

int ip6_common_prefix(const ip6_addr *a, const ip6_addr *b)
{
    int n = 0;
    for (int i = 0; i < 16; i++) {
        u8 x = a->b[i] ^ b->b[i];
        if (!x) { n += 8; continue; }
        while (!(x & 0x80)) { n++; x <<= 1; }
        break;
    }
    return n;
}

char *ip6_str(const ip6_addr *a, char *buf)
{
    static const char hex[] = "0123456789abcdef";
    char *p = buf;
    if (ip6_is_v4(a)) {                                  /* ::ffff:a.b.c.d */
        memcpy(p, "::ffff:", 7);
        ip_str(ip6_v4(a), p + 7);
        return buf;
    }
    int best = -1, bestlen = 1;                          /* longest run of >= 2 zero groups */
    for (int i = 0; i < 8; ) {
        if (get16(a->b + 2 * i)) { i++; continue; }
        int j = i;
        while (j < 8 && !get16(a->b + 2 * j)) j++;
        if (j - i > bestlen) { best = i; bestlen = j - i; }
        i = j;
    }
    for (int i = 0; i < 8; i++) {
        if (i == best) { *p++ = ':'; if (i == 0) *p++ = ':'; i += bestlen - 1; continue; }
        u16 g = get16(a->b + 2 * i);
        int started = 0;
        for (int s = 12; s >= 0; s -= 4) {
            int d = (g >> s) & 15;
            if (d || started || s == 0) { *p++ = hex[d]; started = 1; }
        }
        if (i < 7) *p++ = ':';
    }
    *p = 0;
    return buf;
}

int ip6_parse(const char *s, ip6_addr *out)
{
    u16 g[8];
    int n = 0, gap = -1;
    if (s[0] == ':') { if (s[1] != ':') return 0; s += 2; gap = 0; if (!*s) goto done; }
    for (;;) {
        const char *start = s;
        u32 v = 0;
        int digits = 0;
        for (; digits < 5; s++, digits++) {
            int d = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 :
                    (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
            if (d < 0) break;
            v = v << 4 | (u32)d;
        }
        if (*s == '.') {                                 /* embedded IPv4 tail */
            u32 ip4;
            if (n > 6 || !ip_parse(start, &ip4)) return 0;
            g[n++] = (u16)(ip4 >> 16); g[n++] = (u16)ip4;
            break;
        }
        if (!digits || digits > 4 || n == 8) return 0;
        g[n++] = (u16)v;
        if (!*s) break;
        if (*s != ':') return 0;
        s++;
        if (*s == ':') {
            if (gap >= 0) return 0;
            gap = n;
            s++;
            if (!*s) break;
        }
    }
done:
    if (gap < 0 ? n != 8 : n > 7) return 0;
    memset(out, 0, sizeof *out);
    int tail = gap < 0 ? 0 : n - gap;
    for (int i = 0; i < n - tail; i++) put16(out->b + 2 * i, g[i]);
    for (int i = 0; i < tail; i++) put16(out->b + 16 - 2 * tail + 2 * i, g[n - tail + i]);
    return 1;
}

int ip6_parse_scoped(const char *s, ip6_addr *a, u32 *scope)
{
    char tmp[IP6_STRLEN];
    const char *pct = ng_strchr(s, '%');
    *scope = 0;
    if (!pct) return ip6_parse(s, a);
    if (pct - s >= (long)sizeof tmp || !pct[1]) return 0;
    memcpy(tmp, s, (size_t)(pct - s));
    tmp[pct - s] = 0;
    if (!ip6_parse(tmp, a)) return 0;
    const char *end;
    u32 v = (u32)ng_strtoul(pct + 1, &end, 10);
    if (*end || end == pct + 1) {                        /* "%eth0" */
        for (netif *n = net_ifs; n; n = n->next) if (!strcmp(n->name, pct + 1)) { *scope = (u32)n->ifindex; return 1; }
        return 0;
    }
    *scope = v;
    return 1;
}

char *net_addr_str(const ip6_addr *a, char *buf)
{
    return ip6_is_v4(a) ? ip_str(ip6_v4(a), buf) : ip6_str(a, buf);
}

int net_addr_parse(const char *s, ip6_addr *a)
{
    u32 ip;
    if (ip_parse(s, &ip)) { *a = ip6_from_v4(ip); return 1; }
    return ip6_parse(s, a);
}

/* ---- loopback: frames go into a small queue, delivered by net_poll ------ */
#define LO_SLOTS 64
static struct { int len; u8 data[NB_SIZE]; } *lo_q;
static int lo_head, lo_count;
static netif lo_if;

static int lo_tx(netif *nif, const void *frame, int len)
{
    (void)nif;
    if (lo_count == LO_SLOTS || len > NB_SIZE) return -1;
    int i = (lo_head + lo_count++) % LO_SLOTS;
    memcpy(lo_q[i].data, frame, (size_t)len);
    lo_q[i].len = len;
    return 0;
}

static void lo_poll(netif *nif)
{
    /* Only what is queued now: replies queued while delivering wait for the next poll. */
    for (int n = lo_count; n > 0 && lo_count; n--) {
        int i = lo_head;
        lo_head = (lo_head + 1) % LO_SLOTS;
        lo_count--;
        net_input(nif, lo_q[i].data, lo_q[i].len);
    }
}

/* ---- interfaces ------------------------------------------------------- */
void net_add_if(netif *nif)
{
    if (!nif->mtu) nif->mtu = 1500;
    nif->flags |= NETIF_UP;
    int index = 1;
    netif **pp = &net_ifs;
    while (*pp) { pp = &(*pp)->next; index++; }
    nif->ifindex = index;
    *pp = nif;
    if (net_ip6_enabled) ip6_if_start(nif);
}

netif *net_if_by_index(u32 ifindex)
{
    for (netif *n = net_ifs; n; n = n->next) if ((u32)n->ifindex == ifindex) return n;
    return NULL;
}

/* The Ethernet groups the card must take: one per joined IPv6 group
 * (33:33 + low 32 bits; solicited-node groups of several addresses may
 * share one). Too many for the table: all multicast. */
void net_update_rx_filter(netif *nif)
{
    u8 macs[NETIF_MCAST_MAX][6];
    int n = 0, all = 0;
    for (int i = 0; i < nif->ip6.ngroups; i++) {
        u8 m[6];
        ip6_mcast_mac(&nif->ip6.group[i], m);
        int dup = 0;
        for (int k = 0; k < n; k++) if (!memcmp(macs[k], m, 6)) dup = 1;
        if (dup) continue;
        if (n == NETIF_MCAST_MAX) { all = 1; break; }
        memcpy(macs[n++], m, 6);
    }
    if (n == nif->mcast_count && all == nif->allmulti && !memcmp(macs, nif->mcast, (size_t)n * 6)) return;
    memcpy(nif->mcast, macs, (size_t)n * 6);
    nif->mcast_count = n;
    nif->allmulti = all;
    if (nif->set_rx_filter) nif->set_rx_filter(nif);
}

netif *net_default_if(void)
{
    for (netif *n = net_ifs; n; n = n->next)
        if (!(n->flags & NETIF_NOARP) && n->ip) return n;
    return NULL;
}

void net_init(void)
{
    if (lo_q) return;                                      /* once */
    lo_q = kmalloc(sizeof(*lo_q) * LO_SLOTS);
    if (!lo_q) return;
    strcpy(lo_if.name, "lo");
    lo_if.driver = "loopback";
    lo_if.mtu = 1500;
    lo_if.ip = IP4(127, 0, 0, 1);
    lo_if.mask = IP4(255, 0, 0, 0);
    lo_if.flags = NETIF_NOARP;
    lo_if.tx = lo_tx;
    lo_if.poll = lo_poll;
    net_add_if(&lo_if);
    ng_thread_start(net_poll);                             /* -1 without threads: callers poll */
}

/* ---- receive path and polling ----------------------------------------- */
void net_input(netif *nif, const u8 *frame, int len)
{
    nif->rx_packets++;
    eth_input(nif, frame, len);
}

static u64 last_tick;

void net_poll(void)
{
    NET_LOCK();
    for (netif *n = net_ifs; n; n = n->next) if (n->poll) n->poll(n);
    u64 now = ng_now_ms();
    if (now - last_tick >= 10 || now < last_tick) {
        last_tick = now;
        arp_tick(now);
        ip_tick(now);
        ip6_tick(now);
        nd6_tick(now);
        dhcp6_tick(now);
        tcp_tick(now);
        dhcp_tick(now);
    }
    NET_UNLOCK();
}

void net_wait(void)
{
    net_poll();
    ng_wait();
}
