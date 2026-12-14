/*
 * eth.c - Ethernet framing and ARP (RFC 826). IPv6 frames go to ip6.c;
 * IPv6 neighbours are resolved by nd6.c.
 *
 * ARP cache: 32 entries, valid 5 minutes. A packet for an address that is
 * not resolved yet waits in its entry (one packet; a newer one replaces it)
 * while we ask up to 3 times, one second apart.
 */
#include "net.h"

#define ARP_ENTRIES  32
#define ARP_VALID_MS (5 * 60 * 1000)
#define ARP_RETRY_MS 1000
#define ARP_TRIES    3

typedef struct {
    u32 ip;
    u8  mac[6];
    int state;                  /* 0 free, 1 asking, 2 resolved */
    u64 time;                   /* resolved: when; asking: last request */
    int tries;
    netif *nif;
    nbuf *waiting;              /* packet to send once resolved */
} arp_entry;

static arp_entry arp_cache[ARP_ENTRIES];
static const u8 bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

int eth_send(netif *nif, const u8 dst[6], u16 type, nbuf *nb)
{
    u8 *h = nb_push(nb, 14);
    memcpy(h, dst, 6);
    memcpy(h + 6, nif->mac, 6);
    put16(h + 12, type);
    if (nb->len < 60) { memset(nb_data(nb) + nb->len, 0, (size_t)(60 - nb->len)); nb->len = 60; }   /* minimum frame */
    if (nif->tx(nif, nb_data(nb), nb->len) < 0) { nif->tx_dropped++; return NET_EAGAIN; }
    nif->tx_packets++;
    return 0;
}

static void arp_send(netif *nif, int op, const u8 tha[6], u32 tip, const u8 dst[6])
{
    nbuf nb;
    nb_init(&nb);
    u8 *a = nb_data(&nb);
    put16(a, 1); put16(a + 2, ETH_IP); a[4] = 6; a[5] = 4; put16(a + 6, (u16)op);
    memcpy(a + 8, nif->mac, 6); put32(a + 14, nif->ip);
    memcpy(a + 18, tha, 6);     put32(a + 24, tip);
    nb.len = 28;
    eth_send(nif, dst, ETH_ARP, &nb);
}

void arp_announce(netif *nif)
{
    static const u8 zero[6];
    arp_send(nif, 1, zero, nif->ip, bcast);
}

static arp_entry *arp_find(u32 ip)
{
    for (int i = 0; i < ARP_ENTRIES; i++)
        if (arp_cache[i].state && arp_cache[i].ip == ip) return &arp_cache[i];
    return NULL;
}

static arp_entry *arp_new(u32 ip)
{
    arp_entry *victim = &arp_cache[0];
    for (int i = 0; i < ARP_ENTRIES; i++) {
        if (!arp_cache[i].state) { victim = &arp_cache[i]; break; }
        if (arp_cache[i].time < victim->time) victim = &arp_cache[i];   /* oldest */
    }
    if (victim->waiting) kfree(victim->waiting);
    memset(victim, 0, sizeof *victim);
    victim->ip = ip;
    return victim;
}

int arp_lookup(u32 ip, u8 mac[6])
{
    arp_entry *e = arp_find(ip);
    if (!e || e->state != 2) return 0;
    memcpy(mac, e->mac, 6);
    return 1;
}

static void arp_update(netif *nif, u32 ip, const u8 mac[6], int create)
{
    arp_entry *e = arp_find(ip);
    if (!e) { if (!create) return; e = arp_new(ip); }
    memcpy(e->mac, mac, 6);
    e->state = 2;
    e->time = ng_now_ms();
    e->nif = nif;
    if (e->waiting) {
        nbuf *w = e->waiting;
        e->waiting = NULL;
        eth_send(nif, mac, ETH_IP, w);
        kfree(w);
    }
}

void arp_tick(u64 now)
{
    for (int i = 0; i < ARP_ENTRIES; i++) {
        arp_entry *e = &arp_cache[i];
        if (e->state == 2 && now - e->time > ARP_VALID_MS) e->state = 0;
        if (e->state != 1 || now - e->time < ARP_RETRY_MS) continue;
        if (e->tries >= ARP_TRIES) {                    /* nobody answers: give up */
            if (e->waiting) kfree(e->waiting);
            e->waiting = NULL;
            e->state = 0;
            continue;
        }
        e->tries++;
        e->time = now;
        static const u8 zero[6];
        arp_send(e->nif, 1, zero, e->ip, bcast);
    }
}

/* Send an IP packet (nb holds it) to next_hop on nif. */
int eth_output_ip(netif *nif, u32 next_hop, nbuf *nb)
{
    static const u8 zero[6];
    if (nif->flags & NETIF_NOARP) return eth_send(nif, zero, ETH_IP, nb);
    u32 bc = nif->ip | ~nif->mask;
    if (next_hop == 0xFFFFFFFF || (nif->ip && next_hop == bc)) return eth_send(nif, bcast, ETH_IP, nb);
    if ((next_hop >> 28) == 0xE) {                           /* multicast: 01:00:5e + low 23 bits */
        u8 m[6] = { 0x01, 0x00, 0x5E, (u8)((next_hop >> 16) & 0x7F), (u8)(next_hop >> 8), (u8)next_hop };
        return eth_send(nif, m, ETH_IP, nb);
    }
    arp_entry *e = arp_find(next_hop);
    if (e && e->state == 2) return eth_send(nif, e->mac, ETH_IP, nb);
    if (!e) {
        e = arp_new(next_hop);
        e->state = 1;
        e->nif = nif;
        e->tries = 1;
        e->time = ng_now_ms();
        arp_send(nif, 1, zero, next_hop, bcast);
    }
    nbuf *copy = kmalloc(sizeof *copy);                       /* wait for the answer */
    if (!copy) return NET_ENOMEM;
    memcpy(copy, nb, sizeof *copy);
    if (e->waiting) kfree(e->waiting);
    e->waiting = copy;
    return 0;
}

static void arp_input(netif *nif, const u8 *a, int len)
{
    if (len < 28 || get16(a) != 1 || get16(a + 2) != ETH_IP || a[4] != 6 || a[5] != 4) return;
    int op = get16(a + 6);
    u32 sip = get32(a + 14), tip = get32(a + 24);
    if (!nif->ip) return;
    int for_us = tip == nif->ip;
    arp_update(nif, sip, a + 8, for_us);           /* learn the sender (RFC 826 merge rule) */
    if (op == 1 && for_us) arp_send(nif, 2, a + 8, sip, a + 8);
}

void eth_input(netif *nif, const u8 *f, int len)
{
    if (len < 14) { nif->rx_dropped++; return; }
    u16 type = get16(f + 12);
    if (!(nif->flags & NETIF_NOARP) && !(f[0] & 1) && memcmp(f, nif->mac, 6) != 0) return;  /* not for us */
    if (type == ETH_IP) ip_input(nif, f + 14, len - 14);
    else if (type == ETH_ARP) arp_input(nif, f + 14, len - 14);
    else if (type == ETH_IP6) ip6_input(nif, f + 14, len - 14);
}
