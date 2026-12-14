/*
 * nd6.c - IPv6 Neighbor Discovery (RFC 4861), stateless address
 * autoconfiguration (RFC 4862) with stable-privacy interface ids
 * (RFC 7217) and temporary addresses (RFC 8981), RDNSS/DNSSL (RFC 8106),
 * router preferences (RFC 4191).
 *
 *   - Neighbour cache: 32 entries, states INCOMPLETE -> REACHABLE -> STALE
 *     -> DELAY (5 s) -> PROBE (unicast solicitations) as in RFC 4861 7.3.
 *     Up to 3 packets wait for an INCOMPLETE entry; 3 multicast
 *     solicitations one RetransTimer apart, then the packets are dropped.
 *   - Duplicate address detection for every address (ip6.c runs the
 *     timer, the decision is here): a conflicting address is regenerated
 *     with the next DAD_Counter (stable, up to 3 times) or a new random id
 *     (temporary, up to 3 times); a duplicate EUI-64 link-local address
 *     switches IPv6 off on that interface (RFC 4862 5.4.5).
 *   - Router advertisements: default routers (lifetime, preference),
 *     on-link prefixes, SLAAC for /64 prefixes with the A flag (the
 *     "2 hours" rule of RFC 4862 5.5.3 e), MTU, RDNSS, DNSSL, hop limit,
 *     reachable time, retrans timer; M / O flags start DHCPv6.
 *   - Interface ids: RFC 7217 by default (SHA-256 of prefix, MAC,
 *     DAD_Counter and a secret), EUI-64 if ip6_iid_mode is 0. The secret
 *     is random per boot (Portals Core has no place to keep it yet), so
 *     "stable" means stable while the system runs.
 */
#include "net.h"

#define MAX_MULTICAST_SOLICIT 3
#define MAX_UNICAST_SOLICIT   3
#define DELAY_FIRST_PROBE_MS  5000
#define IDGEN_RETRIES         3
#define TEMP_IDGEN_RETRIES    3
#define TEMP_VALID_MS         (2ull * 86400 * 1000)
#define TEMP_PREF_MS          (86400ull * 1000)
#define MAX_DESYNC_MS         (TEMP_PREF_MS * 4 / 10)
#define REGEN_ADVANCE_MS      5000
#define TWO_HOURS_MS          (7200ull * 1000)

nd_entry nd_cache[ND_ENTRIES];
const char *nd_state_names[] = { "-", "INCOMPLETE", "REACHABLE", "STALE", "DELAY", "PROBE" };
int ip6_iid_mode = 1;
int ip6_use_temporary = 1;
u8  ip6_secret[16];
static u64 desync_ms;

static u32 nd_rnd(u32 n) { return n ? ng_random() % n : 0; }
static u64 secs_ms(u32 s) { return s == 0xFFFFFFFFu ? IP6_FOREVER : (u64)s * 1000; }
static u64 left_ms(u64 until, u64 now) { return until == IP6_FOREVER ? IP6_FOREVER : until > now ? until - now : 0; }
static u64 min64(u64 a, u64 b) { return a < b ? a : b; }

/* ---- SHA-256 (FIPS 180-4), for RFC 7217 ------------------------------------------- */
static const u32 K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha_block(u32 h[8], const u8 *p)
{
    u32 w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 16; i++) w[i] = get32(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    for (int i = 0; i < 64; i++) {
        u32 t1 = k + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        u32 t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}

void sha256(const void *data, size_t len, u8 out[32])
{
    u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const u8 *p = data;
    size_t n = len;
    for (; n >= 64; p += 64, n -= 64) sha_block(h, p);
    u8 last[128] = { 0 };
    memcpy(last, p, n);
    last[n] = 0x80;
    int blocks = n + 9 > 64 ? 2 : 1;
    u64 bits = (u64)len * 8;
    for (int i = 0; i < 8; i++) last[blocks * 64 - 1 - i] = (u8)(bits >> (8 * i));
    for (int b = 0; b < blocks; b++) sha_block(h, last + 64 * b);
    for (int i = 0; i < 8; i++) put32(out + 4 * i, h[i]);
}

/* ---- interface identifiers --------------------------------------------------------- */
static int iid_reserved(const u8 *iid)                   /* RFC 5453 */
{
    static const u8 zero[8], isatap[6] = { 0x02, 0x00, 0x5E, 0xFF, 0xFE, 0x00 },
                    anycast[7] = { 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    return !memcmp(iid, zero, 8) || !memcmp(iid, isatap, 6) || (!memcmp(iid, anycast, 7) && iid[7] >= 0x80);
}

int slaac_iid(netif *nif, const ip6_addr *prefix, int mode, int counter, u8 iid[8])
{
    if (mode == 0) {                                     /* modified EUI-64 (RFC 4291 appendix A) */
        iid[0] = nif->mac[0] ^ 2; iid[1] = nif->mac[1]; iid[2] = nif->mac[2];
        iid[3] = 0xFF; iid[4] = 0xFE;
        iid[5] = nif->mac[3]; iid[6] = nif->mac[4]; iid[7] = nif->mac[5];
        return 0;
    }
    static const u8 zero[16];
    if (!memcmp(ip6_secret, zero, 16))
        for (int i = 0; i < 16; i += 4) put32(ip6_secret + i, ng_random() ^ (u32)ng_now_ms());
    for (int extra = 0; ; extra++) {
        if (mode == 2) {                                 /* random (RFC 8981 3.3.1) */
            put32(iid, ng_random()); put32(iid + 4, ng_random());
        } else {                                         /* RFC 7217: F(Prefix, Net_Iface, Network_ID, DAD_Counter, secret) */
            u8 in[8 + 6 + 1 + 16], h[32];
            memcpy(in, prefix->b, 8);
            memcpy(in + 8, nif->mac, 6);
            in[14] = (u8)(counter + extra);
            memcpy(in + 15, ip6_secret, 16);
            sha256(in, sizeof in, h);
            memcpy(iid, h, 8);
        }
        if (!iid_reserved(iid) || extra > 8) return 0;
    }
}

/* ---- the neighbour cache ------------------------------------------------------------ */
nd_entry *nd6_lookup(const ip6_addr *ip, netif *nif)
{
    for (int i = 0; i < ND_ENTRIES; i++)
        if (nd_cache[i].state && nd_cache[i].nif == nif && ip6_eq(&nd_cache[i].ip, ip)) return &nd_cache[i];
    return NULL;
}

static void nd_drop_queue(nd_entry *e)
{
    for (int i = 0; i < e->nq; i++) kfree(e->q[i]);
    e->nq = 0;
}

static nd_entry *nd_new(const ip6_addr *ip, netif *nif)
{
    nd_entry *v = NULL;
    for (int i = 0; i < ND_ENTRIES && !v; i++) if (!nd_cache[i].state) v = &nd_cache[i];
    for (int i = 0; i < ND_ENTRIES && !v; i++) if (nd_cache[i].state == ND_STALE && !nd_cache[i].router) v = &nd_cache[i];
    if (!v) v = &nd_cache[ng_random() % ND_ENTRIES];
    nd_drop_queue(v);
    memset(v, 0, sizeof *v);
    v->ip = *ip;
    v->nif = nif;
    return v;
}

static void nd_flush(nd_entry *e)
{
    for (int i = 0; i < e->nq; i++) { eth_send(e->nif, e->mac, ETH_IP6, e->q[i]); kfree(e->q[i]); }
    e->nq = 0;
}

static void reachable(nd_entry *e) { e->state = ND_REACHABLE; e->timer = ng_now_ms() + e->nif->ip6.reachable; }

/* A link-layer address learned from NS / RS / RA / redirect (RFC 4861 7.2.3, 6.3.4). */
static void nd_learn(netif *nif, const ip6_addr *ip, const u8 *mac, int router)
{
    nd_entry *e = nd6_lookup(ip, nif);
    if (!e) { e = nd_new(ip, nif); memcpy(e->mac, mac, 6); e->state = ND_STALE; }
    else if (e->state == ND_INCOMPLETE) { memcpy(e->mac, mac, 6); e->state = ND_STALE; nd_flush(e); }
    else if (memcmp(e->mac, mac, 6)) { memcpy(e->mac, mac, 6); e->state = ND_STALE; }
    if (router) e->router = 1;
}

/* Neighbour solicitation: to the solicited-node group (resolution, DAD) or unicast (probe). */
static void send_ns(netif *nif, const ip6_addr *src, const ip6_addr *target, int unicast)
{
    u8 body[4 + 16 + 8];
    memset(body, 0, 4);
    memcpy(body + 4, target->b, 16);
    int len = 20;
    if (!ip6_unspec(src)) { body[20] = 1; body[21] = 1; memcpy(body + 22, nif->mac, 6); len = 28; }   /* source link-layer address */
    ip6_addr dst;
    if (unicast) dst = *target; else ip6_solicited_node(target, &dst);
    icmp6_send(nif, src, &dst, 135, 0, body, len, 255);
}

void nd6_dad_ns(netif *nif, const ip6_addr *target) { send_ns(nif, &ip6_any, target, 0); }

/* The source for a solicitation: the packet's own (if ours and valid), else any valid one on nif. */
static int ns_src(netif *nif, const ip6_addr *hint, const ip6_addr *target, ip6_addr *src)
{
    ip6_ifaddr *ia = hint ? ip6_find_addr(nif, hint) : NULL;
    if (ia && ia->state != A6_TENTATIVE) { *src = ia->addr; return 1; }
    if (ip6_linklocal(nif, src)) return 1;
    (void)target;
    return 0;
}

void nd6_send_rs(netif *nif)
{
    u8 body[4 + 8] = { 0 };
    ip6_addr src = ip6_any;
    int len = 4;
    if (ip6_linklocal(nif, &src)) { body[4] = 1; body[5] = 1; memcpy(body + 6, nif->mac, 6); len = 12; }
    icmp6_send(nif, &src, &ip6_all_routers, 133, 0, body, len, 255);
}

int nd6_output(netif *nif, const ip6_addr *hop, const ip6_addr *src, nbuf *nb)
{
    static const u8 zero[6];
    if (nif->flags & NETIF_NOARP) return eth_send(nif, zero, ETH_IP6, nb);
    if (ip6_is_mcast(hop)) {
        u8 m[6];
        ip6_mcast_mac(hop, m);
        return eth_send(nif, m, ETH_IP6, nb);
    }
    u64 now = ng_now_ms();
    nd_entry *e = nd6_lookup(hop, nif);
    if (e && e->state != ND_INCOMPLETE) {
        if (e->state == ND_STALE) { e->state = ND_DELAY; e->timer = now + DELAY_FIRST_PROBE_MS; }
        return eth_send(nif, e->mac, ETH_IP6, nb);
    }
    if (!e) {
        ip6_addr s;
        if (!ns_src(nif, src, hop, &s)) return NET_EHOSTUNREACH;
        e = nd_new(hop, nif);
        e->state = ND_INCOMPLETE;
        e->probes = 1;
        e->timer = now + nif->ip6.retrans;
        send_ns(nif, &s, hop, 0);
    }
    nbuf *copy = kmalloc(sizeof *copy);
    if (!copy) return NET_ENOMEM;
    memcpy(copy, nb, sizeof *copy);
    if (e->nq == 3) { kfree(e->q[0]); e->q[0] = e->q[1]; e->q[1] = e->q[2]; e->nq = 2; }
    e->q[e->nq++] = copy;
    return 0;
}

void nd6_confirm(const ip6_addr *dst, u32 scope)
{
    ip6_addr hop;
    netif *n = ip6_route(dst, NULL, scope, &hop);
    if (!n || (n->flags & NETIF_NOARP)) return;
    nd_entry *e = nd6_lookup(&hop, n);
    if (e && e->state != ND_INCOMPLETE) reachable(e);
}

void nd6_tick(u64 now)
{
    for (int i = 0; i < ND_ENTRIES; i++) {
        nd_entry *e = &nd_cache[i];
        if (!e->state || now < e->timer) continue;
        ip6_addr s;
        switch (e->state) {
        case ND_INCOMPLETE:
            if (e->probes >= MAX_MULTICAST_SOLICIT || !ns_src(e->nif, NULL, &e->ip, &s)) {
                nd_drop_queue(e);                         /* nobody answers */
                e->state = ND_NONE;
                break;
            }
            e->probes++;
            e->timer = now + e->nif->ip6.retrans;
            send_ns(e->nif, &s, &e->ip, 0);
            break;
        case ND_REACHABLE:
            e->state = ND_STALE;
            e->timer = IP6_FOREVER;
            break;
        case ND_DELAY:
            e->state = ND_PROBE;
            e->probes = 0;
            /* fall through */
        case ND_PROBE:
            if (e->probes >= MAX_UNICAST_SOLICIT || !ns_src(e->nif, NULL, &e->ip, &s)) { e->state = ND_NONE; break; }
            e->probes++;
            e->timer = now + e->nif->ip6.retrans;
            send_ns(e->nif, &s, &e->ip, 1);
            break;
        default:
            e->timer = IP6_FOREVER;
        }
    }
}

/* ---- addresses: ready, duplicate, SLAAC ---------------------------------------------- */
static const char *kind(const ip6_ifaddr *ia)
{
    return (ia->flags & A6F_LINKLOCAL) ? "link-local" : (ia->flags & A6F_TEMPORARY) ? "temporary" :
           (ia->flags & A6F_DHCP) ? "DHCPv6" : "SLAAC";
}

void nd6_addr_ready(netif *nif, ip6_ifaddr *ia)
{
    ip6_if *v = &nif->ip6;
    if ((ia->flags & A6F_LINKLOCAL) && v->rs_left > 0 && !v->ra_seen) v->rs_at = ng_now_ms() + nd_rnd(1000);
    if (ia->flags & A6F_LINKLOCAL) { v->mld_left = 1; v->mld_query = 0; v->mld_at = ng_now_ms() + nd_rnd(200); }   /* reports from fe80:: now */
    /* RFC 4862 5.4.4: tell the neighbours (unsolicited NA) - optional; we let them learn on demand */
}

static ip6_ifaddr *make_temporary(netif *nif, const ip6_addr *prefix, u64 valid_left, u64 pref_left, int counter)
{
    if (!desync_ms) desync_ms = 1 + nd_rnd((u32)(MAX_DESYNC_MS / 1000)) * 1000ull;
    u64 pref = min64(pref_left, TEMP_PREF_MS - desync_ms), valid = min64(valid_left, TEMP_VALID_MS);
    if (pref <= REGEN_ADVANCE_MS) return NULL;            /* RFC 8981 3.4 step 6 */
    ip6_addr a = *prefix;
    slaac_iid(nif, prefix, 2, 0, a.b + 8);
    ip6_ifaddr *ia = ip6_add_addr(nif, &a, 64, A6F_AUTOCONF | A6F_TEMPORARY, valid, pref);
    if (ia) ia->dad_counter = (u8)counter;
    return ia;
}

static ip6_ifaddr *stable_for(netif *nif, const ip6_addr *prefix)
{
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *ia = &nif->ip6.addr[i];
        if (ia->state != A6_FREE && ia->state != A6_DUPLICATE && (ia->flags & A6F_AUTOCONF) &&
            !(ia->flags & A6F_TEMPORARY) && ip6_prefix_match(&ia->addr, prefix, 64)) return ia;
    }
    return NULL;
}

void slaac_regen_temporary(netif *nif, ip6_ifaddr *old)
{
    if (!ip6_use_temporary) return;
    ip6_ifaddr *st = stable_for(nif, &old->addr);
    if (!st || st->state == A6_DEPRECATED) return;
    u64 now = ng_now_ms();
    ip6_addr prefix = old->addr;
    memset(prefix.b + 8, 0, 8);
    make_temporary(nif, &prefix, left_ms(st->valid_until, now), left_ms(st->pref_until, now), 0);
}

void nd6_dad_failed(netif *nif, ip6_ifaddr *ia)
{
    char a[IP6_STRLEN];
    u64 now = ng_now_ms();
    kprintf("[net] %s: %s address %s is already in use on the link (DAD)\n", nif->name, kind(ia), ip6_str(&ia->addr, a));
    ip6_addr old = ia->addr, prefix = ia->addr;
    memset(prefix.b + 8, 0, 8);
    int flags = ia->flags, counter = ia->dad_counter + 1;
    u64 valid = left_ms(ia->valid_until, now), pref = left_ms(ia->pref_until, now);
    ia->state = A6_DUPLICATE;
    ip6_update_groups(nif);
    if (flags & A6F_DHCP) { dhcp6_addr_failed(nif, &old); return; }
    if (flags & A6F_TEMPORARY) {
        if (counter <= TEMP_IDGEN_RETRIES) make_temporary(nif, &prefix, valid, pref, counter);
        return;
    }
    if ((flags & (A6F_AUTOCONF | A6F_LINKLOCAL)) && !(flags & A6F_EUI64) && counter <= IDGEN_RETRIES) {
        ip6_addr a = prefix;                              /* RFC 7217 6: the next DAD_Counter */
        char buf[IP6_STRLEN];
        slaac_iid(nif, &prefix, 1, counter, a.b + 8);
        ip6_ifaddr *n = ip6_add_addr(nif, &a, 64, flags, valid, pref);
        if (n) n->dad_counter = (u8)counter;
        kprintf("[net] %s: trying %s instead\n", nif->name, ip6_str(&a, buf));
        return;
    }
    if (flags & A6F_LINKLOCAL) {                          /* RFC 4862 5.4.5 */
        nif->ip6.disabled = 1;
        kprintf("[net] %s: IPv6 switched off (duplicate link-local address)\n", nif->name);
    }
}

static void slaac(netif *nif, const ip6_addr *pfx, int plen, u32 valid_s, u32 pref_s)
{
    char a[IP6_STRLEN];
    if (plen != 64) {
        kprintf("[net] %s: prefix %s/%d: no SLAAC (interface ids are 64 bits)\n", nif->name, ip6_str(pfx, a), plen);
        return;
    }
    u64 now = ng_now_ms(), valid = secs_ms(valid_s), pref = secs_ms(pref_s);
    ip6_addr prefix = *pfx;
    memset(prefix.b + 8, 0, 8);
    ip6_ifaddr *st = stable_for(nif, &prefix);
    if (!st) {
        if (!valid) return;
        ip6_addr ad = prefix;
        slaac_iid(nif, &prefix, ip6_iid_mode, 0, ad.b + 8);
        st = ip6_add_addr(nif, &ad, 64, A6F_AUTOCONF | (ip6_iid_mode == 0 ? A6F_EUI64 : 0), valid, pref);
        if (st && ip6_use_temporary) make_temporary(nif, &prefix, valid, pref, 0);
        return;
    }
    /* RFC 4862 5.5.3 e): the two-hour rule against short valid lifetimes */
    u64 remaining = left_ms(st->valid_until, now);
    if (valid > TWO_HOURS_MS || valid > remaining) st->valid_until = valid == IP6_FOREVER ? IP6_FOREVER : now + valid;
    else if (remaining > TWO_HOURS_MS) st->valid_until = now + TWO_HOURS_MS;
    st->pref_until = pref == IP6_FOREVER ? IP6_FOREVER : now + pref;
    if (st->state == A6_DEPRECATED && pref) st->state = A6_PREFERRED;
    /* RFC 8981 3.4: temporary addresses follow, within their own limits */
    int have_temp = 0;
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *t = &nif->ip6.addr[i];
        if (t->state == A6_FREE || t->state == A6_DUPLICATE || !(t->flags & A6F_TEMPORARY) ||
            !ip6_prefix_match(&t->addr, &prefix, 64)) continue;
        if (valid != IP6_FOREVER) t->valid_until = min64(t->valid_until, now + valid);
        if (pref != IP6_FOREVER) t->pref_until = min64(t->pref_until, now + pref);
        if (t->state != A6_DEPRECATED && t->pref_until > now) have_temp = 1;
    }
    if (!have_temp && ip6_use_temporary && pref) make_temporary(nif, &prefix, valid, pref, 0);
}

/* ---- router advertisements ------------------------------------------------------------- */
static void dnssl_option(netif *nif, const u8 *o, int olen, u64 life)
{
    ip6_if *v = &nif->ip6;
    u64 now = ng_now_ms();
    for (int i = 8; i < olen && o[i]; ) {
        char name[64];
        int n = 0;
        while (i < olen && o[i]) {
            int l = o[i];
            if (i + 1 + l > olen || n + l + 1 >= (int)sizeof name) return;
            if (n) name[n++] = '.';
            memcpy(name + n, o + i + 1, (size_t)l);
            n += l;
            i += 1 + l;
        }
        i++;
        name[n] = 0;
        int k = -1;
        for (int j = 0; j < IP6_DNS; j++) if (v->dnssl[j].until && !ng_stricmp(v->dnssl[j].name, name)) k = j;
        if (k < 0) for (int j = 0; j < IP6_DNS && k < 0; j++) if (!v->dnssl[j].until) k = j;
        if (k < 0) continue;
        strcpy(v->dnssl[k].name, name);
        v->dnssl[k].until = life ? (life == IP6_FOREVER ? IP6_FOREVER : now + life) : 0;
    }
}

void nd6_ra_input(netif *nif, const ip6_addr *src, const u8 *p, int len)
{
    ip6_if *v = &nif->ip6;
    if (!ip6_is_ll(src) || len < 16) return;
    u64 now = ng_now_ms();
    v->ra_seen = 1;
    u8 flags = p[5];
    u32 life = get16(p + 6), reach = get32(p + 8), retrans = get32(p + 12);
    if (p[4]) v->hop_limit = p[4];
    if (reach && reach <= 3600000 && reach != v->base_reachable) { v->base_reachable = reach; v->reachable = reach / 2 + nd_rnd(reach); }
    if (retrans) v->retrans = retrans;
    int prf = (flags >> 3) & 3, pref = prf == 1 ? 1 : prf == 3 ? -1 : 0;
    ip6_router *r = NULL, *free_r = NULL;
    for (int i = 0; i < IP6_ROUTERS; i++) {
        if (v->router[i].until > now && ip6_eq(&v->router[i].addr, src)) r = &v->router[i];
        if (v->router[i].until <= now && !free_r) free_r = &v->router[i];
    }
    if (life) {
        if (!r && (r = free_r)) {
            char a[IP6_STRLEN];
            kprintf("[net] %s: IPv6 router %s\n", nif->name, ip6_str(src, a));
        }
        if (r) { r->addr = *src; r->until = now + life * 1000ull; r->pref = pref; }
    } else if (r) r->until = 0;

    for (int o = 16; o + 8 <= len; ) {
        int olen = p[o + 1] * 8;
        if (!olen || o + olen > len) return;              /* malformed: RFC 4861 4.6 */
        const u8 *x = p + o;
        switch (x[0]) {
        case 1:                                           /* source link-layer address */
            nd_learn(nif, src, x + 2, 1);
            break;
        case 5: {                                         /* MTU */
            u32 mtu = get32(x + 4);
            if (mtu >= IP6_MIN_MTU && mtu <= nif->mtu) v->mtu = mtu;
            break;
        }
        case 3: {                                         /* prefix information */
            if (olen < 32) break;
            int plen = x[2];
            u32 valid = get32(x + 4), pref_s = get32(x + 8);
            ip6_addr pfx;
            memcpy(pfx.b, x + 16, 16);
            if (ip6_is_ll(&pfx) || pref_s > valid || plen > 128) break;
            if (x[3] & 0x80) {                            /* L: on-link */
                int k = -1;
                for (int i = 0; i < IP6_PREFIXES; i++)
                    if (v->prefix[i].until > now && v->prefix[i].plen == plen && ip6_prefix_match(&v->prefix[i].prefix, &pfx, plen)) k = i;
                if (k < 0 && valid) for (int i = 0; i < IP6_PREFIXES && k < 0; i++) if (v->prefix[i].until <= now) k = i;
                if (k >= 0) {
                    v->prefix[k].prefix = pfx;
                    v->prefix[k].plen = (u8)plen;
                    v->prefix[k].until = valid ? (valid == 0xFFFFFFFFu ? IP6_FOREVER : now + valid * 1000ull) : 0;
                }
            }
            if (x[3] & 0x40) slaac(nif, &pfx, plen, valid, pref_s);   /* A: autonomous */
            break;
        }
        case 25: {                                        /* RDNSS (RFC 8106) */
            if (olen < 24) break;
            u64 lt = secs_ms(get32(x + 4));
            for (int a = 8; a + 16 <= olen; a += 16) {
                ip6_addr d;
                memcpy(d.b, x + a, 16);
                int k = -1;
                for (int j = 0; j < IP6_DNS; j++) if (v->rdnss[j].until > now && ip6_eq(&v->rdnss[j].addr, &d)) k = j;
                if (k < 0) for (int j = 0; j < IP6_DNS && k < 0; j++) if (v->rdnss[j].until <= now) k = j;
                if (k < 0) continue;
                v->rdnss[k].addr = d;
                v->rdnss[k].until = lt ? (lt == IP6_FOREVER ? IP6_FOREVER : now + lt) : 0;
            }
            break;
        }
        case 31:                                          /* DNSSL (RFC 8106) */
            if (olen >= 16) dnssl_option(nif, x, olen, secs_ms(get32(x + 4)));
            break;
        }
        o += olen;
    }
    v->ra_managed = (flags & 0x80) != 0;
    v->ra_other = (flags & 0x40) != 0;
    if (v->ra_managed) dhcp6_start(nif, 1);
    else if (v->ra_other) dhcp6_start(nif, 0);
}

/* ---- input ------------------------------------------------------------------------------ */
static const u8 *find_opt(const u8 *p, int len, int from, int type)
{
    for (int o = from; o + 8 <= len; ) {
        int olen = p[o + 1] * 8;
        if (!olen || o + olen > len) return NULL;
        if (p[o] == type) return p + o;
        o += olen;
    }
    return NULL;
}

static int opts_ok(const u8 *p, int len, int from)
{
    for (int o = from; o < len; ) {
        if (o + 2 > len || !p[o + 1] || o + p[o + 1] * 8 > len) return 0;
        o += p[o + 1] * 8;
    }
    return 1;
}

void nd6_input(netif *nif, const ip6_addr *src, const ip6_addr *dst, int hlim, const u8 *p, int len)
{
    if (hlim != 255 || p[1] != 0 || (nif->flags & NETIF_NOARP)) return;    /* RFC 4861 6.1, 7.1 */
    int type = p[0];
    if (type == 135 || type == 136) {
        if (len < 24 || !opts_ok(p, len, 24)) return;
        ip6_addr target;
        memcpy(target.b, p + 8, 16);
        if (ip6_is_mcast(&target)) return;
        const u8 *ll = find_opt(p, len, 24, type == 135 ? 1 : 2);
        ip6_ifaddr *ia = ip6_find_addr(nif, &target);
        if (type == 135) {                                /* neighbour solicitation */
            int dad = ip6_unspec(src);
            if (dad && (ll || dst->b[0] != 0xFF || dst->b[11] != 1 || dst->b[12] != 0xFF)) return;
            if (!ia) return;
            if (ia->state == A6_TENTATIVE) {              /* someone else wants it too */
                if (dad) nd6_dad_failed(nif, ia);
                return;
            }
            if (!dad && ll) nd_learn(nif, src, ll + 2, 0);
            u8 body[4 + 16 + 8] = { 0 };
            body[0] = dad ? 0x20 : 0x60;                  /* (S)olicited, (O)verride */
            memcpy(body + 4, target.b, 16);
            body[20] = 2; body[21] = 1; memcpy(body + 22, nif->mac, 6);   /* target link-layer address */
            icmp6_send(nif, &ia->addr, dad ? &ip6_all_nodes : src, 136, 0, body, sizeof body, 255);
            return;
        }
        /* neighbour advertisement */
        int R = (p[4] & 0x80) != 0, S = (p[4] & 0x40) != 0, O = (p[4] & 0x20) != 0;
        if (S && ip6_is_mcast(dst)) return;
        if (ia) {
            if (ia->state == A6_TENTATIVE) nd6_dad_failed(nif, ia);
            else {
                char a[IP6_STRLEN];
                kprintf("[net] %s: another node claims our address %s\n", nif->name, ip6_str(&target, a));
            }
            return;
        }
        nd_entry *e = nd6_lookup(&target, nif);
        if (!e) return;
        if (e->state == ND_INCOMPLETE) {
            if (!ll) return;
            memcpy(e->mac, ll + 2, 6);
            if (S) reachable(e); else { e->state = ND_STALE; e->timer = IP6_FOREVER; }
            e->router = R;
            nd_flush(e);
            return;
        }
        int differ = ll && memcmp(ll + 2, e->mac, 6);
        if (!O && differ) { if (e->state == ND_REACHABLE) { e->state = ND_STALE; e->timer = IP6_FOREVER; } return; }
        if (ll) memcpy(e->mac, ll + 2, 6);
        if (S) reachable(e);
        else if (differ) { e->state = ND_STALE; e->timer = IP6_FOREVER; }
        if (e->router && !R)                              /* no longer a router (RFC 4861 7.2.5) */
            for (int i = 0; i < IP6_ROUTERS; i++) if (ip6_eq(&nif->ip6.router[i].addr, &target)) nif->ip6.router[i].until = 0;
        e->router = R;
        return;
    }
    if (type == 134) {                                    /* router advertisement */
        if (!opts_ok(p, len, 16)) return;
        nd6_ra_input(nif, src, p, len);
    }
    /* 133 router solicitation: we are no router; 137 redirect: not supported (yet) */
}
