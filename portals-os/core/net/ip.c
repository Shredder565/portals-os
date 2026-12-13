/*
 * ip.c - IPv4 (RFC 791) and ICMP echo (RFC 792).
 *
 * Routing: our own addresses and 127/8 go over loopback; addresses on an
 * interface's subnet go straight there; everything else to that
 * interface's gateway. We never fragment what we send (TCP keeps to the
 * MSS; bigger UDP datagrams are refused with NET_EMSGSIZE) but reassemble
 * what we receive: 4 slots of up to 16 KB, dropped after 5 seconds.
 */
#include "net.h"

static u16 ip_id = 1;
netif *ip_bcast_if;               /* DHCP: the interface for 255.255.255.255 */

int ip_is_local(u32 ip)
{
    for (netif *n = net_ifs; n; n = n->next) if (n->ip && n->ip == ip) return 1;
    return 0;
}

static netif *lo(void)
{
    for (netif *n = net_ifs; n; n = n->next) if (n->flags & NETIF_NOARP) return n;
    return NULL;
}

netif *ip_route(u32 dst, u32 src, u32 *next_hop)
{
    *next_hop = dst;
    if ((dst >> 24) == 127 || (net_local_shortcut && ip_is_local(dst))) return lo();
    if (src && (src >> 24) != 127)                       /* a bound socket: its own interface */
        for (netif *n = net_ifs; n; n = n->next)
            if (n->ip == src && !(n->flags & NETIF_NOARP)) {
                if ((dst & n->mask) != (n->ip & n->mask) && dst != 0xFFFFFFFF) *next_hop = n->gw;
                return n;
            }
    for (netif *n = net_ifs; n; n = n->next)
        if (!(n->flags & NETIF_NOARP) && n->ip && (dst & n->mask) == (n->ip & n->mask)) return n;
    netif *d = net_default_if();
    if (dst == 0xFFFFFFFF) {                              /* broadcast (DHCP): first real NIC */
        if (ip_bcast_if) return ip_bcast_if;
        for (netif *n = net_ifs; n; n = n->next) if (!(n->flags & NETIF_NOARP)) return n;
        return NULL;
    }
    if (!d || !d->gw) return NULL;
    *next_hop = d->gw;
    return d;
}

u32 ip_src_for(u32 dst)
{
    u32 hop;
    netif *n = ip_route(dst, 0, &hop);
    if (!n) return 0;
    if ((n->flags & NETIF_NOARP) && (dst >> 24) != 127) return dst;   /* to ourselves */
    return n->ip;
}

int ip_output(nbuf *nb, u32 src, u32 dst, u8 proto)
{
    u32 hop;
    netif *nif = ip_route(dst, src, &hop);
    if (!nif) return NET_ENETUNREACH;
    if (nb->len + 20 > nif->mtu) return NET_EMSGSIZE;
    if (!src) src = nif->ip;
    u8 *h = nb_push(nb, 20);
    h[0] = 0x45; h[1] = 0;
    put16(h + 2, (u16)nb->len);
    put16(h + 4, ip_id++);
    put16(h + 6, 0x4000);                                /* don't fragment */
    h[8] = 64; h[9] = proto;
    put16(h + 10, 0);
    put32(h + 12, src); put32(h + 16, dst);
    put16(h + 10, csum_fold(csum_add(0, h, 20)));
    return eth_output_ip(nif, hop, nb);
}

/* ---- ICMP echo ------------------------------------------------------------ */
static struct { u16 id, seq; int got; } ping_wait;

static void icmp_input(netif *nif, u32 src, u32 dst, const u8 *p, int len)
{
    (void)nif;
    if (len < 8 || csum_fold(csum_add(0, p, (size_t)len)) != 0) return;
    if (p[0] == 8) {                                     /* echo request: answer */
        if (dst != nif->ip && (dst >> 24) != 127 && !ip_is_local(dst)) return;   /* not to broadcasts */
        nbuf nb;
        nb_init(&nb);
        if (len > NB_SIZE - NB_HEADROOM) return;
        u8 *r = nb_data(&nb);
        memcpy(r, p, (size_t)len);
        r[0] = 0; put16(r + 2, 0);
        put16(r + 2, csum_fold(csum_add(0, r, (size_t)len)));
        nb.len = len;
        ip_output(&nb, dst, src, IP_ICMP);
    } else if (p[0] == 0 && get16(p + 4) == ping_wait.id && get16(p + 6) == ping_wait.seq) {
        ping_wait.got = 1;
    }
}

int net_ping(u32 dst, int size, int timeout_ms)
{
    static u16 seq;
    if (size < 0 || size > 1400) return NET_EINVAL;
    nbuf nb;
    nb_init(&nb);
    u8 *p = nb_data(&nb);
    NET_LOCK();
    ping_wait.id = 0x5054;                               /* "PT" */
    ping_wait.seq = ++seq;
    ping_wait.got = 0;
    p[0] = 8; p[1] = 0; put16(p + 2, 0);
    put16(p + 4, ping_wait.id); put16(p + 6, ping_wait.seq);
    for (int i = 0; i < size; i++) p[8 + i] = (u8)('a' + i % 23);
    nb.len = 8 + size;
    put16(p + 2, csum_fold(csum_add(0, p, (size_t)nb.len)));
    int r = ip_output(&nb, 0, dst, IP_ICMP);
    NET_UNLOCK();
    if (r < 0) return r;
    u64 start = ng_now_ms();
    while (!ping_wait.got) {
        if (ng_now_ms() - start >= (u64)timeout_ms) return NET_ETIMEDOUT;
        net_wait();
    }
    return (int)(ng_now_ms() - start);
}

/* ---- fragment reassembly -------------------------------------------------- */
#define REASS_SLOTS 4
#define REASS_MAX   16384
typedef struct {
    u32 src, dst; u16 id; u8 proto;
    int used, total;                     /* total: payload length once the last fragment came */
    u64 started;
    u8 *data;                            /* REASS_MAX bytes */
    u8 have[REASS_MAX / 8 / 8];          /* one bit per 8-byte block */
} reass_t;
static reass_t reass[REASS_SLOTS];

static void deliver(netif *nif, u32 src, u32 dst, u8 proto, const u8 *p, int len)
{
    if (proto == IP_ICMP) icmp_input(nif, src, dst, p, len);
    else if (proto == IP_UDP) udp_input(nif, src, dst, p, len);
    else if (proto == IP_TCP) tcp_input(nif, src, dst, p, len);
}

static void reassemble(netif *nif, u32 src, u32 dst, u8 proto, u16 id, int off, int more, const u8 *p, int len)
{
    reass_t *r = NULL, *free_slot = NULL;
    for (int i = 0; i < REASS_SLOTS; i++) {
        reass_t *s = &reass[i];
        if (s->used && s->src == src && s->dst == dst && s->id == id && s->proto == proto) r = s;
        if (!s->used && !free_slot) free_slot = s;
    }
    if (!r) {
        if (!free_slot) return;                         /* all busy: drop */
        r = free_slot;
        if (!r->data && !(r->data = kmalloc(REASS_MAX))) return;
        r->src = src; r->dst = dst; r->id = id; r->proto = proto;
        r->used = 1; r->total = -1; r->started = ng_now_ms();
        memset(r->have, 0, sizeof r->have);
    }
    if (off + len > REASS_MAX || (more && (len & 7))) { r->used = 0; return; }
    memcpy(r->data + off, p, (size_t)len);
    for (int b = off / 8; b < (off + len + 7) / 8; b++) r->have[b / 8] |= (u8)(1 << (b % 8));
    if (!more) r->total = off + len;
    if (r->total < 0) return;
    for (int b = 0; b < (r->total + 7) / 8; b++) if (!(r->have[b / 8] & (1 << (b % 8)))) return;
    r->used = 0;
    deliver(nif, src, dst, proto, r->data, r->total);
}

void ip_tick(u64 now)
{
    for (int i = 0; i < REASS_SLOTS; i++)
        if (reass[i].used && now - reass[i].started > 5000) reass[i].used = 0;
}

void ip_input(netif *nif, const u8 *h, int len)
{
    if (len < 20 || (h[0] >> 4) != 4) { nif->rx_dropped++; return; }
    int hl = (h[0] & 15) * 4, tot = get16(h + 2);
    if (hl < 20 || tot < hl || tot > len || csum_fold(csum_add(0, h, (size_t)hl)) != 0) { nif->rx_dropped++; return; }
    u32 src = get32(h + 12), dst = get32(h + 16);
    int ok = (nif->flags & NETIF_NOARP) || !nif->ip || dst == nif->ip || dst == 0xFFFFFFFF ||
             dst == (nif->ip | ~nif->mask) || (dst >> 28) == 0xE;
    if (!ok) return;                                    /* we do not forward */
    u16 frag = get16(h + 6);
    int off = (frag & 0x1FFF) * 8, more = (frag & 0x2000) != 0;
    if (off || more) reassemble(nif, src, dst, h[9], get16(h + 4), off, more, h + hl, tot - hl);
    else deliver(nif, src, dst, h[9], h + hl, tot - hl);
}
