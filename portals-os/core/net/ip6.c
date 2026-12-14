/*
 * ip6.c - IPv6 (RFC 8200), ICMPv6 (RFC 4443), MLDv2 reports (RFC 3810),
 * path MTU discovery (RFC 8201), address selection (RFC 6724).
 *
 *   - Addresses: per interface (netif.ip6), each with a state (tentative
 *     while duplicate address detection runs, preferred, deprecated) and
 *     lifetimes; the link-local fe80::/64 address on every Ethernet
 *     interface, ::1 on loopback. SLAAC, DAD and neighbours: nd6.c.
 *   - Routing: ::1 and our own addresses over loopback; link-local and
 *     multicast destinations on the given (or first) interface; on-link
 *     prefixes from router advertisements; everything else to a default
 *     router (highest RFC 4191 preference, reachable ones first).
 *   - Received: hop-by-hop and destination options are checked (unknown
 *     options as their two top bits say), a routing header with segments
 *     left is refused (parameter problem), fragments are reassembled
 *     (4 datagrams of up to 16 KB, 60 s, any overlap drops the datagram:
 *     RFC 5722; atomic fragments are taken as they are: RFC 6946).
 *   - Sent: fragmented when bigger than the path MTU (UDP; TCP keeps to
 *     its MSS). "Packet too big" lowers the path MTU (not below 1280) for
 *     10 minutes and makes TCP resend at once with the smaller size.
 *   - ICMPv6 errors we send are rate limited (10 per second) and never
 *     about errors, multicast (except too big / option) or :: sources.
 */
#include "net.h"

#define REASS_SLOTS 4
#define REASS_MAX   16384
#define REASS_MS    60000
#define PMTU_SLOTS  16
#define PMTU_MS     (10 * 60 * 1000)
#define REGEN_ADVANCE_MS 5000        /* RFC 8981 3.8: 2 + TEMP_IDGEN_RETRIES * DupAddrDetectTransmits * RetransTimer */

int ip6_dad_transmits = 1;

static u32 rnd6(u32 n) { return n ? ng_random() % n : 0; }

/* ---- addresses ---------------------------------------------------------------- */
ip6_ifaddr *ip6_find_addr(netif *nif, const ip6_addr *a)
{
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *ia = &nif->ip6.addr[i];
        if (ia->state != A6_FREE && ia->state != A6_DUPLICATE && ip6_eq(&ia->addr, a)) return ia;
    }
    return NULL;
}

netif *ip6_addr_if(const ip6_addr *a)
{
    for (netif *n = net_ifs; n; n = n->next) if (ip6_find_addr(n, a)) return n;
    return NULL;
}

int ip6_is_local(const ip6_addr *a)
{
    for (netif *n = net_ifs; n; n = n->next) {
        ip6_ifaddr *ia = ip6_find_addr(n, a);
        if (ia && ia->state != A6_TENTATIVE) return 1;
    }
    return 0;
}

int ip6_linklocal(netif *nif, ip6_addr *out)
{
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *ia = &nif->ip6.addr[i];
        if ((ia->state == A6_PREFERRED || ia->state == A6_DEPRECATED) && ip6_is_ll(&ia->addr)) {
            if (out) *out = ia->addr;
            return 1;
        }
    }
    return 0;
}

static u64 until(u64 now, u64 ms) { return ms == IP6_FOREVER ? IP6_FOREVER : now + ms; }

ip6_ifaddr *ip6_add_addr(netif *nif, const ip6_addr *a, int plen, int flags, u64 valid_ms, u64 pref_ms)
{
    ip6_ifaddr *ia = ip6_find_addr(nif, a);
    if (ia) return ia;
    for (int i = 0; i < IP6_ADDRS && !ia; i++) if (nif->ip6.addr[i].state == A6_FREE) ia = &nif->ip6.addr[i];
    for (int i = 0; i < IP6_ADDRS && !ia; i++) if (nif->ip6.addr[i].state == A6_DUPLICATE) ia = &nif->ip6.addr[i];
    if (!ia) return NULL;
    u64 now = ng_now_ms();
    memset(ia, 0, sizeof *ia);
    ia->addr = *a;
    ia->plen = (u8)plen;
    ia->flags = (u8)flags;
    ia->valid_until = until(now, valid_ms);
    ia->pref_until = until(now, pref_ms);
    ia->created = now;
    if ((nif->flags & NETIF_NOARP) || ip6_dad_transmits <= 0) {
        ia->state = pref_ms ? A6_PREFERRED : A6_DEPRECATED;
    } else {
        ia->state = A6_TENTATIVE;
        ia->dad_left = (u8)ip6_dad_transmits;
        ia->dad_at = now + rnd6((flags & A6F_LINKLOCAL) ? 1000 : 200);   /* RFC 4862 5.4.2: a random delay first */
    }
    ip6_update_groups(nif);
    return ia;
}

void ip6_del_addr(netif *nif, ip6_ifaddr *ia)
{
    ia->state = A6_FREE;
    ip6_update_groups(nif);
}

/* ---- multicast groups and MLDv2 ------------------------------------------------- */
void ip6_mcast_mac(const ip6_addr *a, u8 mac[6])
{
    mac[0] = 0x33; mac[1] = 0x33;
    memcpy(mac + 2, a->b + 12, 4);
}

void ip6_solicited_node(const ip6_addr *a, ip6_addr *out)
{
    static const u8 pfx[13] = { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xFF };
    memcpy(out->b, pfx, 13);
    memcpy(out->b + 13, a->b + 13, 3);
}

static int joined(netif *nif, const ip6_addr *g)
{
    if (ip6_eq(g, &ip6_all_nodes)) return 1;
    for (int i = 0; i < nif->ip6.ngroups; i++) if (ip6_eq(&nif->ip6.group[i], g)) return 1;
    return 0;
}

/* One MLDv2 report: records of type rtype for the groups (ff02::1 is never reported). */
static void mld_send(netif *nif, const ip6_addr *groups, int n, int rtype)
{
    nbuf nb;
    nb_init(&nb);
    u8 *p = nb_data(&nb);
    int count = 0, o = 8;
    for (int i = 0; i < n && o + 20 <= 8 + 20 * IP6_GROUPS; i++) {
        if (ip6_eq(&groups[i], &ip6_all_nodes) || ip6_scope(&groups[i]) < 2) continue;
        p[o] = (u8)rtype; p[o + 1] = 0; put16(p + o + 2, 0);
        memcpy(p + o + 4, groups[i].b, 16);
        o += 20; count++;
    }
    if (!count) return;
    p[0] = 143; p[1] = 0; put16(p + 2, 0); put16(p + 4, 0); put16(p + 6, (u16)count);
    nb.len = o;
    static const ip6_addr mld_routers = { { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x16 } };
    ip6_addr src = ip6_any;                              /* RFC 3590: :: until the link-local address is ours */
    ip6_linklocal(nif, &src);
    put16(p + 2, csum_fold(csum_add(csum_pseudo6(&src, &mld_routers, (u32)o, IP6_ICMP), p, (size_t)o)));
    ip6_output_if(&nb, nif, &src, &mld_routers, IP6_ICMP, 1, IP6F_RALERT);
}

void ip6_update_groups(netif *nif)
{
    ip6_if *v = &nif->ip6;
    ip6_addr g[IP6_GROUPS];
    int n = 0;
    if (!(nif->flags & NETIF_NOARP)) {
        g[n++] = ip6_all_nodes;
        for (int i = 0; i < IP6_ADDRS && n < IP6_GROUPS; i++) {
            ip6_ifaddr *ia = &v->addr[i];
            if (ia->state == A6_FREE || ia->state == A6_DUPLICATE) continue;
            ip6_addr sn;
            ip6_solicited_node(&ia->addr, &sn);
            int dup = 0;
            for (int k = 0; k < n; k++) if (ip6_eq(&g[k], &sn)) dup = 1;
            if (!dup) g[n++] = sn;
        }
    }
    int changed = n != v->ngroups;
    for (int i = 0; i < v->ngroups; i++) {
        int still = 0;
        for (int k = 0; k < n; k++) if (ip6_eq(&g[k], &v->group[i])) still = 1;
        if (!still) {
            changed = 1;
            if (v->mld_nleave < 4) v->mld_leave[v->mld_nleave++] = v->group[i];
        }
    }
    for (int k = 0; k < n && !changed; k++) if (!ip6_eq(&g[k], &v->group[k])) changed = 1;
    if (!changed) return;
    memcpy(v->group, g, sizeof(ip6_addr) * (size_t)n);
    v->ngroups = n;
    net_update_rx_filter(nif);
    if (nif->flags & NETIF_NOARP) return;
    v->mld_left = 2;                                     /* unsolicited report, robustness: twice, 1 s apart */
    v->mld_query = 0;
    v->mld_at = ng_now_ms();
}

void mld_input(netif *nif, const ip6_addr *src, const u8 *p, int len)
{
    (void)src;
    if (len < 24) return;
    u32 code = get16(p + 4), delay = code;               /* ms (MLDv1; MLDv2 below 32768) */
    if (len >= 28 && code >= 32768) delay = ((code & 0xFFF) | 0x1000) << (((code >> 12) & 7) + 3);   /* MLDv2 exponent */
    ip6_addr g;
    memcpy(g.b, p + 8, 16);
    if (!ip6_is_any(&g) && !joined(nif, &g)) return;
    if (delay > 1000) delay = 1000;
    nif->ip6.mld_left = 1;
    nif->ip6.mld_query = 1;
    nif->ip6.mld_at = ng_now_ms() + rnd6(delay + 1);
}

void mld_tick(netif *nif, u64 now)
{
    ip6_if *v = &nif->ip6;
    if (v->mld_left <= 0 || now < v->mld_at) return;
    v->mld_left--;
    v->mld_at = now + 1000;
    if (v->mld_nleave) { mld_send(nif, v->mld_leave, v->mld_nleave, 3); v->mld_nleave = 0; }   /* CHANGE_TO_INCLUDE {}: left */
    mld_send(nif, v->group, v->ngroups, v->mld_query ? 2 : 4);   /* MODE_IS_EXCLUDE / CHANGE_TO_EXCLUDE {}: ours */
}

/* ---- the interface comes up ------------------------------------------------------- */
void ip6_if_start(netif *nif)
{
    ip6_if *v = &nif->ip6;
    if (v->up) return;
    v->up = 1;
    v->hop_limit = 64;
    v->base_reachable = 30000;
    v->reachable = 15000 + rnd6(30000);                   /* RFC 4861 6.3.2: 0.5 .. 1.5 x base */
    v->retrans = 1000;
    if (nif->flags & NETIF_NOARP) {
        ip6_add_addr(nif, &ip6_loopback, 128, A6F_STATIC, IP6_FOREVER, IP6_FOREVER);
        return;
    }
    ip6_addr ll = { { 0xFE, 0x80 } };
    slaac_iid(nif, &ll, ip6_iid_mode, 0, ll.b + 8);
    ip6_add_addr(nif, &ll, 64, A6F_LINKLOCAL | (ip6_iid_mode == 0 ? A6F_EUI64 : 0), IP6_FOREVER, IP6_FOREVER);
    v->rs_left = 3;                                      /* MAX_RTR_SOLICITATIONS, once the link-local address is ours */
    v->rs_at = IP6_FOREVER;
    ip6_update_groups(nif);
}

/* ---- routing and source address selection ------------------------------------------ */
static netif *lo6_if(void)
{
    for (netif *n = net_ifs; n; n = n->next) if (n->flags & NETIF_NOARP) return n;
    return NULL;
}

static int usable(netif *n) { return !(n->flags & NETIF_NOARP) && n->ip6.up && !n->ip6.disabled; }

static int on_link(netif *n, const ip6_addr *dst, u64 now)
{
    for (int i = 0; i < IP6_PREFIXES; i++)
        if (n->ip6.prefix[i].until > now && ip6_prefix_match(&n->ip6.prefix[i].prefix, dst, n->ip6.prefix[i].plen)) return 1;
    return 0;
}

netif *ip6_route(const ip6_addr *dst, const ip6_addr *src, u32 scope, ip6_addr *next_hop)
{
    *next_hop = *dst;
    if (ip6_is_loopback(dst) || (net_local_shortcut && ip6_is_local(dst))) return lo6_if();
    netif *want = NULL;
    if (scope) {
        want = net_if_by_index(scope);
        if (!want || !usable(want)) return NULL;
    } else if (src && !ip6_unspec(src) && !ip6_is_loopback(src)) {
        want = ip6_addr_if(src);
        if (want && !usable(want)) want = NULL;
    }
    if (ip6_is_mcast(dst) || ip6_is_ll(dst)) {
        if (want) return want;
        for (netif *n = net_ifs; n; n = n->next) if (usable(n)) return n;
        return NULL;
    }
    u64 now = ng_now_ms();
    for (netif *n = net_ifs; n; n = n->next)
        if (usable(n) && (!want || n == want) && on_link(n, dst, now)) return n;
    netif *best = NULL;
    ip6_router *br = NULL;
    int best_score = -100;
    for (netif *n = net_ifs; n; n = n->next) {
        if (!usable(n) || (want && n != want)) continue;
        for (int i = 0; i < IP6_ROUTERS; i++) {
            ip6_router *r = &n->ip6.router[i];
            if (r->until <= now) continue;
            nd_entry *e = nd6_lookup(&r->addr, n);
            int score = r->pref * 4 + (e && e->state != ND_INCOMPLETE ? 1 : 0);   /* RFC 4861 6.3.6 */
            if (score > best_score) { best_score = score; best = n; br = r; }
        }
    }
    if (!best) return NULL;
    *next_hop = br->addr;
    return best;
}

/* RFC 6724 5: is A a better source than B for dst? */
static int better_src(const ip6_ifaddr *a, const ip6_ifaddr *b, const ip6_addr *d)
{
    if (ip6_eq(&a->addr, d)) return 1;                                  /* rule 1 */
    if (ip6_eq(&b->addr, d)) return 0;
    int sa = ip6_scope(&a->addr), sb = ip6_scope(&b->addr), sd = ip6_scope(d);
    if (sa < sb) return sa >= sd;                                       /* rule 2 */
    if (sb < sa) return sb < sd;
    if (a->state != b->state) return a->state == A6_PREFERRED;          /* rule 3 */
    int ta = (a->flags & A6F_TEMPORARY) != 0, tb = (b->flags & A6F_TEMPORARY) != 0;
    if (ta != tb) return ip6_use_temporary ? ta : tb;                   /* rule 7 */
    return ip6_common_prefix(&a->addr, d) > ip6_common_prefix(&b->addr, d);   /* rule 8 */
}

static ip6_ifaddr *src_on_if(netif *n, const ip6_addr *dst)
{
    ip6_ifaddr *best = NULL;
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *ia = &n->ip6.addr[i];
        if (ia->state != A6_PREFERRED && ia->state != A6_DEPRECATED) continue;
        if (!best || better_src(ia, best, dst)) best = ia;
    }
    return best;
}

int ip6_src_for(const ip6_addr *dst, u32 scope, ip6_addr *src)
{
    ip6_addr hop;
    netif *n = ip6_route(dst, NULL, scope, &hop);
    if (!n) return NET_ENETUNREACH;
    if (n->flags & NETIF_NOARP) { *src = ip6_is_loopback(dst) ? ip6_loopback : *dst; return 0; }
    ip6_ifaddr *ia = src_on_if(n, dst);
    if (!ia) return NET_ENETUNREACH;
    *src = ia->addr;
    return 0;
}

/* ---- path MTU ------------------------------------------------------------------------- */
static struct { ip6_addr dst; u32 mtu; u64 until; } pmtu[PMTU_SLOTS];

static u32 link_mtu(netif *n) { return n->ip6.mtu ? n->ip6.mtu : n->mtu; }

u32 ip6_path_mtu(const ip6_addr *dst, u32 scope)
{
    ip6_addr hop;
    netif *n = ip6_route(dst, NULL, scope, &hop);
    u32 m = n ? link_mtu(n) : IP6_MIN_MTU;
    u64 now = ng_now_ms();
    for (int i = 0; i < PMTU_SLOTS; i++)
        if (pmtu[i].until > now && ip6_eq(&pmtu[i].dst, dst) && pmtu[i].mtu < m) m = pmtu[i].mtu;
    return m;
}

static void pmtu_update(const ip6_addr *dst, u32 mtu)
{
    if (mtu < IP6_MIN_MTU) mtu = IP6_MIN_MTU;            /* RFC 8201 4 */
    u64 now = ng_now_ms();
    int k = 0;
    for (int i = 0; i < PMTU_SLOTS; i++) {
        if (pmtu[i].until > now && ip6_eq(&pmtu[i].dst, dst)) { k = i; break; }
        if (pmtu[i].until < pmtu[k].until) k = i;
    }
    if (pmtu[k].until > now && ip6_eq(&pmtu[k].dst, dst) && pmtu[k].mtu <= mtu) return;   /* never raise */
    char a[IP6_STRLEN];
    kprintf("[net] path MTU to %s: %u\n", ip6_str(dst, a), mtu);
    pmtu[k].dst = *dst;
    pmtu[k].mtu = mtu;
    pmtu[k].until = now + PMTU_MS;
}

/* ---- sending ------------------------------------------------------------------------------ */
static void ip6_header(u8 *h, int plen, u8 nh, int hlim, const ip6_addr *src, const ip6_addr *dst)
{
    put32(h, 0x60000000);
    put16(h + 4, (u16)plen);
    h[6] = nh; h[7] = (u8)hlim;
    memcpy(h + 8, src->b, 16);
    memcpy(h + 24, dst->b, 16);
}

static int fragment(nbuf *nb, netif *nif, const ip6_addr *hop, const ip6_addr *src, const ip6_addr *dst,
                    u8 proto, int hlim, u32 mtu)
{
    int chunk = (int)((mtu - 40 - 8) & ~7u), total = nb->len, r = 0;
    u32 id = ng_random();                                /* RFC 7739: not predictable */
    nbuf *f = kmalloc(sizeof *f);
    if (!f) return NET_ENOMEM;
    for (int off = 0; off < total && r >= 0; off += chunk) {
        int n = total - off < chunk ? total - off : chunk;
        nb_init(f);
        memcpy(nb_data(f), nb_data(nb) + off, (size_t)n);
        f->len = n;
        u8 *fh = nb_push(f, 8);
        fh[0] = proto; fh[1] = 0;
        put16(fh + 2, (u16)(off | (off + n < total)));
        put32(fh + 4, id);
        int plen = f->len;
        ip6_header(nb_push(f, 40), plen, IP6_FRAGMENT, hlim, src, dst);
        r = nd6_output(nif, hop, src, f);
    }
    kfree(f);
    return r;
}

static int xmit6(nbuf *nb, netif *nif, const ip6_addr *hop, const ip6_addr *src, const ip6_addr *dst,
                u8 proto, int hlim, int flags, u32 mtu)
{
    int ext = (flags & IP6F_RALERT) ? 8 : 0;
    if (40 + ext + nb->len > (int)mtu) {
        if (ext || (nif->flags & NETIF_NOARP)) return NET_EMSGSIZE;
        return fragment(nb, nif, hop, src, dst, proto, hlim, mtu);
    }
    if (ext) {                                           /* hop-by-hop: router alert (MLD), PadN */
        u8 *x = nb_push(nb, 8);
        x[0] = proto; x[1] = 0; x[2] = 5; x[3] = 2; put16(x + 4, 0); x[6] = 1; x[7] = 0;
        proto = IP6_HOPOPT;
    }
    int plen = nb->len;                                  /* (before nb_push: argument order is unspecified) */
    ip6_header(nb_push(nb, 40), plen, proto, hlim, src, dst);
    return nd6_output(nif, hop, src, nb);
}

int ip6_output_if(nbuf *nb, netif *nif, const ip6_addr *src, const ip6_addr *dst, u8 proto, int hlim, int flags)
{
    if (!nif->ip6.up) return NET_ENETUNREACH;
    return xmit6(nb, nif, dst, src, dst, proto, hlim ? hlim : nif->ip6.hop_limit, flags, link_mtu(nif));
}

int ip6_output(nbuf *nb, const ip6_addr *src, const ip6_addr *dst, u8 proto, u32 scope)
{
    ip6_addr hop, s;
    netif *n = ip6_route(dst, src, scope, &hop);
    if (!n) return NET_ENETUNREACH;
    if (src && !ip6_unspec(src)) s = *src;
    else if (ip6_src_for(dst, scope, &s)) return NET_ENETUNREACH;
    int hlim = ip6_is_mcast(dst) ? 1 : (n->ip6.hop_limit ? n->ip6.hop_limit : 64);
    u32 mtu = (n->flags & NETIF_NOARP) ? n->mtu : ip6_path_mtu(dst, scope);
    return xmit6(nb, n, &hop, &s, dst, proto, hlim, 0, mtu);
}

/* ---- ICMPv6 ---------------------------------------------------------------------------------- */
int icmp6_send(netif *nif, const ip6_addr *src, const ip6_addr *dst, int type, int code,
               const void *body, int len, int hlim)
{
    nbuf nb;
    nb_init(&nb);
    if (len < 0 || len > NB_SIZE - NB_HEADROOM - 4) return NET_EMSGSIZE;
    u8 *p = nb_data(&nb);
    p[0] = (u8)type; p[1] = (u8)code; put16(p + 2, 0);
    if (len) memcpy(p + 4, body, (size_t)len);
    nb.len = 4 + len;
    ip6_addr s;
    if (src) s = *src;
    else if (nif) {
        ip6_ifaddr *ia = src_on_if(nif, dst);
        if (!ia) return NET_ENETUNREACH;
        s = ia->addr;
    } else if (ip6_src_for(dst, 0, &s)) return NET_ENETUNREACH;
    put16(p + 2, csum_fold(csum_add(csum_pseudo6(&s, dst, (u32)nb.len, IP6_ICMP), p, (size_t)nb.len)));
    if (nif) return ip6_output_if(&nb, nif, &s, dst, IP6_ICMP, hlim, 0);
    return ip6_output(&nb, &s, dst, IP6_ICMP, 0);
}

static u64 err_tokens_at;
static int err_tokens = 10;

void icmp6_error(netif *nif, const u8 *pkt, int len, int type, int code, u32 param)
{
    if (len < 40) return;
    ip6_addr src, dst;
    memcpy(src.b, pkt + 8, 16);
    memcpy(dst.b, pkt + 24, 16);
    if (ip6_unspec(&src) || ip6_is_mcast(&src)) return;
    if (ip6_is_mcast(&dst) && type != 2 && !(type == 4 && code == 2)) return;
    if (pkt[6] == IP6_ICMP && len > 40 && pkt[40] < 128) return;     /* never about an error */
    u64 now = ng_now_ms();                               /* token bucket: 10 per second */
    if (now - err_tokens_at >= 100) {
        int add = (int)((now - err_tokens_at) / 100);
        err_tokens = err_tokens + add > 10 ? 10 : err_tokens + add;
        err_tokens_at = now;
    }
    if (err_tokens <= 0) return;
    err_tokens--;
    static u8 body[IP6_MIN_MTU - 40 - 8 + 4];            /* under the stack's lock */
    int n = len < IP6_MIN_MTU - 48 ? len : IP6_MIN_MTU - 48;
    put32(body, param);
    memcpy(body + 4, pkt, (size_t)n);
    ip6_ifaddr *ia = ip6_is_mcast(&dst) ? NULL : ip6_find_addr(nif, &dst);
    netif *out = ip6_is_ll(&src) ? nif : NULL;
    icmp6_send(out, ia ? &ia->addr : NULL, &src, type, code, body, 4 + n, 0);
}

static struct { u16 id, seq; int got, err; } ping6_wait;

/* An error about one of our packets: find what it was about. */
static void icmp6_error_input(int type, int code, const u8 *p, int len)
{
    if (len < 8 + 40) return;
    const u8 *in = p + 8;
    int inlen = len - 8;
    ip6_addr idst;
    memcpy(idst.b, in + 24, 16);
    if (type == 2) pmtu_update(&idst, get32(p + 4));
    u8 nh = in[6];
    int off = 40;
    while ((nh == IP6_HOPOPT || nh == IP6_DSTOPT || nh == IP6_ROUTING || nh == IP6_FRAGMENT) && off + 8 <= inlen) {
        if (nh == IP6_FRAGMENT) { if (get16(in + off + 2) & ~7u) return; nh = in[off]; off += 8; continue; }
        nh = in[off];
        off += (in[off + 1] + 1) * 8;
    }
    if (off + 8 > inlen) return;
    const u8 *t = in + off;
    if (nh == IP_TCP) tcp_icmp6(&idst, get16(t), get16(t + 2), type, code);
    else if (nh == IP6_ICMP && t[0] == 128 && get16(t + 4) == ping6_wait.id && get16(t + 6) == ping6_wait.seq && type != 2)
        ping6_wait.err = type == 3 ? NET_ETIMEDOUT : NET_EHOSTUNREACH;
}

static void icmp6_input(netif *nif, const ip6_addr *src, const ip6_addr *dst, int hlim, const u8 *p, int len, int tentative)
{
    if (len < 4 || csum_fold(csum_add(csum_pseudo6(src, dst, (u32)len, IP6_ICMP), p, (size_t)len)) != 0) {
        nif->rx_dropped++;
        return;
    }
    int type = p[0];
    if (tentative && type != 135 && type != 136) return;
    if (type >= 133 && type <= 137) { nd6_input(nif, src, dst, hlim, p, len); return; }
    switch (type) {
    case 128: {                                          /* echo request */
        if (len < 8 || ip6_unspec(src) || ip6_is_mcast(src)) return;
        int lo = (nif->flags & NETIF_NOARP) != 0;
        ip6_ifaddr *ia = ip6_is_mcast(dst) || lo ? NULL : ip6_find_addr(nif, dst);
        if (!ia && !lo && !ip6_is_mcast(dst)) return;
        netif *out = ip6_is_ll(src) && !lo ? nif : NULL;
        icmp6_send(out, ia ? &ia->addr : (lo ? dst : NULL), src, 129, 0, p + 4, len - 4, 0);
        break;
    }
    case 129:                                            /* echo reply */
        if (len >= 8 && get16(p + 4) == ping6_wait.id && get16(p + 6) == ping6_wait.seq) ping6_wait.got = 1;
        break;
    case 1: case 2: case 3: case 4:
        icmp6_error_input(type, p[1], p, len);
        break;
    case 130:
        mld_input(nif, src, p, len);
        break;
    }
}

int net_ping6(const ip6_addr *dst, u32 scope, int size, int timeout_ms)
{
    static u16 seq;
    if (size < 0 || size > 1400) return NET_EINVAL;
    u8 body[4 + 1400];
    NET_LOCK();
    ping6_wait.id = 0x5036;                              /* "P6" */
    ping6_wait.seq = ++seq;
    ping6_wait.got = 0;
    ping6_wait.err = 0;
    put16(body, ping6_wait.id); put16(body + 2, ping6_wait.seq);
    for (int i = 0; i < size; i++) body[4 + i] = (u8)('a' + i % 23);
    netif *n = NULL;
    if (ip6_is_ll(dst) || ip6_is_mcast(dst)) {
        ip6_addr hop;
        n = ip6_route(dst, NULL, scope, &hop);
        if (!n) { NET_UNLOCK(); return NET_ENETUNREACH; }
        if (n->flags & NETIF_NOARP) n = NULL;
    }
    int r = icmp6_send(n, NULL, dst, 128, 0, body, 4 + size, 0);
    NET_UNLOCK();
    if (r < 0) return r;
    u64 start = ng_now_ms();
    while (!ping6_wait.got) {
        if (ping6_wait.err) return ping6_wait.err;
        if (ng_now_ms() - start >= (u64)timeout_ms) return NET_ETIMEDOUT;
        net_wait();
    }
    return (int)(ng_now_ms() - start);
}

int net_ping_addr(const ip6_addr *dst, u32 scope, int size, int timeout_ms)
{
    return ip6_is_v4(dst) ? net_ping(ip6_v4(dst), size, timeout_ms) : net_ping6(dst, scope, size, timeout_ms);
}

/* ---- receiving -------------------------------------------------------------------------------- */
typedef struct {
    ip6_addr src, dst; u32 id;
    int used, total, first_len;
    u8 nh;                               /* next header after the fragment header */
    netif *nif;
    u64 started;
    u8 *data, *first;                    /* first: the offset-0 fragment as received (for time exceeded) */
    u8 have[REASS_MAX / 8 / 8];
} reass6_t;
static reass6_t reass6[REASS_SLOTS];

static void process6(netif *nif, const u8 *pkt, int len, u8 nh, int off, int nh_off, int tentative);

/* Hop-by-hop / destination options: 0 to go on, -1 to drop (an ICMP error may have been sent). */
static int options(netif *nif, const u8 *pkt, int pktlen, int off, int hlen, int mcast)
{
    int end = off + hlen;
    for (int i = off + 2; i < end; ) {
        u8 type = pkt[i];
        if (type == 0) { i++; continue; }                /* Pad1 */
        if (i + 2 > end || i + 2 + pkt[i + 1] > end) return -1;
        if (type != 1 && type != 5) {                    /* PadN and router alert are fine */
            switch (type >> 6) {
            case 0: break;
            case 1: return -1;
            case 2: icmp6_error(nif, pkt, pktlen, 4, 2, (u32)i); return -1;
            case 3: if (!mcast) icmp6_error(nif, pkt, pktlen, 4, 2, (u32)i); return -1;
            }
        }
        i += 2 + pkt[i + 1];
    }
    return 0;
}

static void reassemble6(netif *nif, const u8 *pkt, int len, int off)
{
    const u8 *fh = pkt + off;
    int foff = get16(fh + 2) & ~7, more = fh[3] & 1;
    const u8 *data = fh + 8;
    int n = len - off - 8;
    if (!foff && !more) { process6(nif, pkt, len, fh[0], off + 8, off, 0); return; }   /* atomic fragment */
    if (more && (n & 7)) { icmp6_error(nif, pkt, len, 4, 0, 4); return; }
    if (n <= 0) return;
    ip6_addr src, dst;
    memcpy(src.b, pkt + 8, 16);
    memcpy(dst.b, pkt + 24, 16);
    u32 id = get32(fh + 4);
    reass6_t *r = NULL, *free_slot = NULL;
    for (int i = 0; i < REASS_SLOTS; i++) {
        reass6_t *s = &reass6[i];
        if (s->used && s->id == id && ip6_eq(&s->src, &src) && ip6_eq(&s->dst, &dst)) r = s;
        if (!s->used && !free_slot) free_slot = s;
    }
    if (!r) {
        if (!free_slot) return;
        r = free_slot;
        if (!r->data && !(r->data = kmalloc(REASS_MAX))) return;
        r->src = src; r->dst = dst; r->id = id; r->nif = nif;
        r->used = 1; r->total = -1; r->first_len = 0; r->started = ng_now_ms();
        memset(r->have, 0, sizeof r->have);
    }
    if (foff + n > REASS_MAX) { r->used = 0; return; }
    for (int b = foff / 8; b < (foff + n + 7) / 8; b++)
        if (r->have[b / 8] & (1 << (b % 8))) { r->used = 0; return; }   /* overlap: RFC 5722 */
    if (!more && r->total >= 0) { r->used = 0; return; }
    if (r->total >= 0 && foff + n > r->total) { r->used = 0; return; }
    memcpy(r->data + foff, data, (size_t)n);
    for (int b = foff / 8; b < (foff + n + 7) / 8; b++) r->have[b / 8] |= (u8)(1 << (b % 8));
    if (!more) r->total = foff + n;
    if (!foff) {
        r->nh = fh[0];
        int keep = len < IP6_MIN_MTU - 48 ? len : IP6_MIN_MTU - 48;
        if (!r->first) r->first = kmalloc(IP6_MIN_MTU);
        if (r->first) { memcpy(r->first, pkt, (size_t)keep); r->first_len = keep; }
    }
    if (r->total < 0 || !r->first_len) return;
    for (int b = 0; b < (r->total + 7) / 8; b++) if (!(r->have[b / 8] & (1 << (b % 8)))) return;
    r->used = 0;
    u8 *whole = kmalloc((size_t)(40 + r->total));
    if (!whole) return;
    memcpy(whole, pkt, 40);
    put16(whole + 4, (u16)r->total);
    whole[6] = r->nh;
    memcpy(whole + 40, r->data, (size_t)r->total);
    process6(nif, whole, 40 + r->total, r->nh, 40, 6, 0);
    kfree(whole);
}

void ip6_reass_tick(u64 now)
{
    for (int i = 0; i < REASS_SLOTS; i++) {
        reass6_t *r = &reass6[i];
        if (!r->used || now - r->started < REASS_MS) continue;
        r->used = 0;
        if (r->first_len) icmp6_error(r->nif, r->first, r->first_len, 3, 1, 0);   /* reassembly time exceeded */
    }
}

static void process6(netif *nif, const u8 *pkt, int len, u8 nh, int off, int nh_off, int tentative)
{
    ip6_addr src, dst;
    memcpy(src.b, pkt + 8, 16);
    memcpy(dst.b, pkt + 24, 16);
    int mcast = ip6_is_mcast(&dst);
    for (;;) {
        if (nh == IP6_HOPOPT || nh == IP6_DSTOPT || nh == IP6_ROUTING) {
            if (nh == IP6_HOPOPT && off != 40) { icmp6_error(nif, pkt, len, 4, 1, (u32)nh_off); return; }
            if (off + 8 > len) return;
            int hlen = (pkt[off + 1] + 1) * 8;
            if (off + hlen > len) return;
            if (nh == IP6_ROUTING) {
                if (pkt[off + 3]) { icmp6_error(nif, pkt, len, 4, 0, (u32)(off + 2)); return; }   /* segments left */
            } else if (options(nif, pkt, len, off, hlen, mcast)) return;
            nh_off = off;
            nh = pkt[off];
            off += hlen;
            continue;
        }
        if (nh == IP6_FRAGMENT) {
            if (off + 8 > len || tentative) return;
            reassemble6(nif, pkt, len, off);
            return;
        }
        if (nh == IP6_NONE) return;
        break;
    }
    const u8 *p = pkt + off;
    int n = len - off;
    if (tentative && nh != IP6_ICMP) return;
    if (nh == IP6_ICMP) icmp6_input(nif, &src, &dst, pkt[7], p, n, tentative);
    else if (nh == IP_UDP) udp_input6(nif, &src, &dst, p, n, pkt, len);
    else if (nh == IP_TCP) tcp_input6(nif, &src, &dst, p, n);
    else icmp6_error(nif, pkt, len, 4, 1, (u32)nh_off);  /* unrecognized next header */
}

void ip6_input(netif *nif, const u8 *h, int len)
{
    if (len < 40 || (h[0] >> 4) != 6) { nif->rx_dropped++; return; }
    int plen = get16(h + 4);
    if (40 + plen > len) { nif->rx_dropped++; return; }
    if (!nif->ip6.up) return;
    ip6_addr src, dst;
    memcpy(src.b, h + 8, 16);
    memcpy(dst.b, h + 24, 16);
    if (ip6_is_mcast(&src)) { nif->rx_dropped++; return; }
    int tentative = 0;
    if (!(nif->flags & NETIF_NOARP)) {
        if (ip6_is_loopback(&src) || ip6_is_loopback(&dst) || nif->ip6.disabled) return;
        if (ip6_is_mcast(&dst)) {
            if (!joined(nif, &dst)) return;
        } else {
            ip6_ifaddr *ia = ip6_find_addr(nif, &dst);
            if (!ia) return;                             /* we do not forward */
            tentative = ia->state == A6_TENTATIVE;
        }
    }
    process6(nif, h, 40 + plen, h[6], 40, 6, tentative);
}

/* ---- RFC 6724 destination address ordering -------------------------------------------------------- */
static const struct { u8 p[16]; u8 len, prec, label; } policy[] = {
    { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 128, 50, 0 },
    { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF }, 96, 35, 4 },
    { { 0x20, 0x02 }, 16, 30, 2 },
    { { 0x20, 0x01, 0, 0 }, 32, 5, 5 },
    { { 0xFC }, 7, 3, 13 },
    { { 0 }, 96, 1, 3 },
    { { 0xFE, 0xC0 }, 10, 1, 11 },
    { { 0x3F, 0xFE }, 16, 1, 12 },
    { { 0 }, 0, 40, 1 },
};

static void classify(const ip6_addr *a, int *prec, int *label)
{
    /* RFC 6724 10.6: a ULA /48 we have an address in ranks above IPv4 (precedence 45, label 14) */
    if ((a->b[0] & 0xFE) == 0xFC)
        for (netif *n = net_ifs; n; n = n->next)
            for (int i = 0; i < IP6_ADDRS; i++)
                if ((n->ip6.addr[i].state == A6_PREFERRED || n->ip6.addr[i].state == A6_DEPRECATED) &&
                    ip6_prefix_match(&n->ip6.addr[i].addr, a, 48)) { *prec = 45; *label = 14; return; }
    int best = -1;
    for (unsigned i = 0; i < sizeof policy / sizeof policy[0]; i++) {
        ip6_addr p;
        memcpy(p.b, policy[i].p, 16);
        if (ip6_prefix_match(&p, a, policy[i].len) && (best < 0 || policy[i].len > policy[best].len)) best = (int)i;
    }
    *prec = policy[best].prec;
    *label = policy[best].label;
}

typedef struct { ip6_addr d, s; int has_src, deprecated, scope_d, scope_s, prec, label_d, label_s; } dinfo;

static void dest_info(const ip6_addr *d, dinfo *x)
{
    x->d = *d;
    x->has_src = 0;
    x->deprecated = 0;
    if (ip6_is_v4(d)) {
        u32 s = ip_src_for(ip6_v4(d));
        if (s) { x->has_src = 1; x->s = ip6_from_v4(s); }
    } else if (!ip6_src_for(d, 0, &x->s)) {
        x->has_src = 1;
        netif *n = ip6_addr_if(&x->s);
        ip6_ifaddr *ia = n ? ip6_find_addr(n, &x->s) : NULL;
        x->deprecated = ia && ia->state == A6_DEPRECATED;
    }
    x->scope_d = ip6_scope(d);
    x->scope_s = x->has_src ? ip6_scope(&x->s) : 0;
    classify(d, &x->prec, &x->label_d);
    int p;
    x->label_s = -1;
    if (x->has_src) classify(&x->s, &p, &x->label_s);
}

/* > 0 if a should come before b (RFC 6724 6) */
static int dest_cmp(const dinfo *a, const dinfo *b)
{
    if (a->has_src != b->has_src) return a->has_src ? 1 : -1;                                   /* rule 1 */
    int ma = a->scope_d == a->scope_s, mb = b->scope_d == b->scope_s;
    if (ma != mb) return ma ? 1 : -1;                                                           /* rule 2 */
    if (a->deprecated != b->deprecated) return a->deprecated ? -1 : 1;                          /* rule 3 */
    int la = a->label_s == a->label_d, lb = b->label_s == b->label_d;
    if (la != lb) return la ? 1 : -1;                                                           /* rule 5 */
    if (a->prec != b->prec) return a->prec > b->prec ? 1 : -1;                                  /* rule 6 */
    if (a->scope_d != b->scope_d) return a->scope_d < b->scope_d ? 1 : -1;                      /* rule 8 */
    if (a->has_src && b->has_src && !ip6_is_v4(&a->d) && !ip6_is_v4(&b->d)) {                   /* rule 9 */
        int ca = ip6_common_prefix(&a->s, &a->d), cb = ip6_common_prefix(&b->s, &b->d);
        if (ca > 64) ca = 64;
        if (cb > 64) cb = 64;
        if (ca != cb) return ca > cb ? 1 : -1;
    }
    return 0;                                                                                   /* rule 10 */
}

void net_sort_dest(ip6_addr *list, int n)
{
    if (n < 2 || n > 16) return;
    dinfo d[16];
    for (int i = 0; i < n; i++) dest_info(&list[i], &d[i]);
    for (int i = 1; i < n; i++) {                        /* insertion sort: stable (rule 10) */
        dinfo x = d[i];
        int j = i - 1;
        while (j >= 0 && dest_cmp(&x, &d[j]) > 0) { d[j + 1] = d[j]; j--; }
        d[j + 1] = x;
    }
    for (int i = 0; i < n; i++) list[i] = d[i].d;
}

/* ---- timers ------------------------------------------------------------------------------------- */
static const char *addr_kind(const ip6_ifaddr *ia)
{
    if (ia->flags & A6F_LINKLOCAL) return "link-local";
    if (ia->flags & A6F_TEMPORARY) return "temporary";
    if (ia->flags & A6F_DHCP) return "DHCPv6";
    if (ia->flags & A6F_AUTOCONF) return (ia->flags & A6F_EUI64) ? "SLAAC EUI-64" : "SLAAC stable";
    return "static";
}

void slaac_regen_temporary(netif *nif, ip6_ifaddr *old);   /* nd6.c */

void ip6_tick(u64 now)
{
    char a[IP6_STRLEN];
    for (netif *n = net_ifs; n; n = n->next) {
        ip6_if *v = &n->ip6;
        if (!v->up) continue;
        for (int i = 0; i < IP6_ADDRS; i++) {
            ip6_ifaddr *ia = &v->addr[i];
            if (ia->state == A6_FREE || ia->state == A6_DUPLICATE) continue;
            if (now >= ia->valid_until) {
                kprintf("[net] %s: %s address %s expired\n", n->name, addr_kind(ia), ip6_str(&ia->addr, a));
                ip6_del_addr(n, ia);
                continue;
            }
            if (ia->state == A6_TENTATIVE) {
                if (now < ia->dad_at) continue;
                if (ia->dad_left) {
                    ia->dad_left--;
                    ia->dad_at = now + v->retrans;
                    nd6_dad_ns(n, &ia->addr);
                    continue;
                }
                ia->state = now < ia->pref_until ? A6_PREFERRED : A6_DEPRECATED;
                kprintf("[net] %s: %s address %s is ours (DAD done)\n", n->name, addr_kind(ia), ip6_str(&ia->addr, a));
                nd6_addr_ready(n, ia);
                continue;
            }
            if (ia->state == A6_PREFERRED && now >= ia->pref_until) ia->state = A6_DEPRECATED;
            if ((ia->flags & A6F_TEMPORARY) && !ia->regen_done && ia->pref_until != IP6_FOREVER &&
                now + REGEN_ADVANCE_MS >= ia->pref_until) {
                ia->regen_done = 1;
                slaac_regen_temporary(n, ia);
            }
        }
        for (int i = 0; i < IP6_ROUTERS; i++)
            if (v->router[i].until && v->router[i].until <= now) v->router[i].until = 0;
        for (int i = 0; i < IP6_PREFIXES; i++)
            if (v->prefix[i].until && v->prefix[i].until <= now) v->prefix[i].until = 0;
        for (int i = 0; i < IP6_DNS; i++) {
            if (v->rdnss[i].until && v->rdnss[i].until <= now) v->rdnss[i].until = 0;
            if (v->dnssl[i].until && v->dnssl[i].until <= now) v->dnssl[i].until = 0;
        }
        if (!(n->flags & NETIF_NOARP) && !v->disabled) {
            if (v->rs_left > 0 && now >= v->rs_at && !v->ra_seen) {
                v->rs_left--;
                v->rs_at = now + 4000;                   /* RTR_SOLICITATION_INTERVAL */
                nd6_send_rs(n);
            }
            mld_tick(n, now);
        }
    }
    ip6_reass_tick(now);
}
