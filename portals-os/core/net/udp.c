/*
 * udp.c - UDP (RFC 768) over IPv4 and IPv6 (RFC 8200 8.1: the checksum
 * is mandatory over IPv6). Each socket keeps a queue of received
 * datagrams (up to 64 KB of them; more are dropped, as UDP allows).
 *
 * Addresses are ip6_addr; IPv4 ones in v4-mapped form. A pcb's fam says
 * which IP versions it takes (an AF_INET6 socket with IPV6_V6ONLY off
 * takes both). An IPv6 datagram for a port nobody has gets "port
 * unreachable" (ICMPv6, rate limited).
 */
#include "net.h"

#define UDP_QUEUE_MAX (64 * 1024)
static udp_pcb *udp_pcbs;
static u16 udp_next_port = 49152;

static int port_used(u16 port, const ip6_addr *ip, u8 fam)
{
    for (udp_pcb *u = udp_pcbs; u; u = u->next)
        if (u->lport == port && (u->fam & fam) && (ip6_unspec(&u->lip) || !ip || ip6_unspec(ip) || ip6_eq(&u->lip, ip)))
            return 1;
    return 0;
}

udp_pcb *udp_new(void)
{
    udp_pcb *u = kmalloc(sizeof *u);
    if (!u) return NULL;
    memset(u, 0, sizeof *u);
    u->fam = NET_FAM_V4;
    NET_LOCK();
    u->next = udp_pcbs;
    udp_pcbs = u;
    NET_UNLOCK();
    return u;
}

int udp_bind6(udp_pcb *u, const ip6_addr *ip, u16 port)
{
    u8 fam = u->fam;
    if (ip && !ip6_unspec(ip)) {
        fam &= ip6_is_v4(ip) ? NET_FAM_V4 : NET_FAM_V6;
        if (!fam) return NET_EINVAL;
        if (!ip6_is_v4(ip) && !ip6_addr_if(ip)) return NET_EADDRNOTAVAIL;
    }
    NET_LOCK();
    int r = 0;
    if (!port) {
        for (int i = 0; i < 16384 && !port; i++) {
            u16 p = udp_next_port++;
            if (udp_next_port < 49152) udp_next_port = 49152;
            if (!port_used(p, ip, fam)) port = p;
        }
        if (!port) r = NET_EADDRINUSE;
    } else if (port_used(port, ip, fam)) r = NET_EADDRINUSE;
    if (!r) { u->lip = ip ? *ip : ip6_any; u->lport = port; u->fam = fam; }
    NET_UNLOCK();
    return r;
}

int udp_bind(udp_pcb *u, u32 ip, u16 port)
{
    ip6_addr a = ip6_from_v4(ip);
    return udp_bind6(u, ip ? &a : NULL, port);
}

int udp_connect6(udp_pcb *u, const ip6_addr *ip, u16 port, u32 scope)
{
    if (!u->lport) { int r = udp_bind6(u, NULL, 0); if (r) return r; }
    u->rip = *ip; u->rport = port; u->scope = scope;
    return 0;
}

int udp_connect(udp_pcb *u, u32 ip, u16 port)
{
    ip6_addr a = ip6_from_v4(ip);
    return udp_connect6(u, &a, port, 0);
}

int udp_sendto6(udp_pcb *u, const void *data, int len, const ip6_addr *dst, u16 dport, u32 scope)
{
    if (!dst) { dst = &u->rip; dport = u->rport; scope = u->scope; }
    if (ip6_unspec(dst) || !dport) return NET_ENOTCONN;
    int v4 = ip6_is_v4(dst);
    if (len < 0 || len > NB_SIZE - NB_HEADROOM - 8) return NET_EMSGSIZE;
    if (v4 && len > NB_SIZE - NB_HEADROOM - 8 - 20) return NET_EMSGSIZE;
    if (!u->lport) { int r = udp_bind6(u, NULL, 0); if (r) return r; }
    u->sent = 1;
    nbuf nb;
    nb_init(&nb);
    memcpy(nb_data(&nb) + 8, data, (size_t)len);
    nb.len = len + 8;
    u8 *h = nb_data(&nb);
    put16(h, u->lport); put16(h + 2, dport); put16(h + 4, (u16)nb.len); put16(h + 6, 0);
    int r;
    NET_LOCK();
    if (v4) {
        u32 src = !ip6_unspec(&u->lip) && ip6_is_v4(&u->lip) ? ip6_v4(&u->lip) : ip_src_for(ip6_v4(dst));
        u16 c = csum_fold(csum_add(csum_pseudo(src, ip6_v4(dst), IP_UDP, (u16)nb.len), h, (size_t)nb.len));
        put16(h + 6, c ? c : 0xFFFF);
        r = ip_output(&nb, src, ip6_v4(dst), IP_UDP);
    } else {
        ip6_addr src;
        if (!ip6_unspec(&u->lip) && !ip6_is_v4(&u->lip)) src = u->lip;
        else if ((r = ip6_src_for(dst, scope, &src)) < 0) { NET_UNLOCK(); return r; }
        u16 c = csum_fold(csum_add(csum_pseudo6(&src, dst, (u32)nb.len, IP_UDP), h, (size_t)nb.len));
        put16(h + 6, c ? c : 0xFFFF);
        r = ip6_output(&nb, &src, dst, IP_UDP, scope);
    }
    NET_UNLOCK();
    return r < 0 ? r : len;
}

int udp_sendto(udp_pcb *u, const void *data, int len, u32 dst, u16 dport)
{
    if (!dst) return udp_sendto6(u, data, len, NULL, 0, 0);
    ip6_addr a = ip6_from_v4(dst);
    return udp_sendto6(u, data, len, &a, dport, 0);
}

int udp_recvfrom6(udp_pcb *u, void *buf, int len, ip6_addr *src, u16 *sport, u32 *scope)
{
    NET_LOCK();
    udp_dgram *d = u->q;
    if (!d) { NET_UNLOCK(); return NET_EAGAIN; }
    int peek = (len & NET_PEEK) != 0;
    len &= ~NET_PEEK;
    int n = d->len < len ? d->len : len;                  /* the rest of a long datagram is lost */
    memcpy(buf, d->data, (size_t)n);
    if (!peek) {
        u->q = d->next;
        if (!u->q) u->qtail = NULL;
        u->qbytes -= d->len;
    }
    if (src) *src = d->src;
    if (sport) *sport = d->sport;
    if (scope) *scope = d->scope;
    NET_UNLOCK();
    if (!peek) kfree(d);
    return n;
}

int udp_recvfrom(udp_pcb *u, void *buf, int len, u32 *src, u16 *sport)
{
    ip6_addr a;
    int n = udp_recvfrom6(u, buf, len, &a, sport, NULL);
    if (n >= 0 && src) *src = ip6_v4(&a);
    return n;
}

void udp_free(udp_pcb *u)
{
    NET_LOCK();
    for (udp_pcb **pp = &udp_pcbs; *pp; pp = &(*pp)->next)
        if (*pp == u) { *pp = u->next; break; }
    NET_UNLOCK();
    while (u->q) { udp_dgram *d = u->q; u->q = d->next; kfree(d); }
    kfree(u);
}

/* After the checksum: find the socket, queue the datagram. 0 if nobody wanted it. */
static int udp_deliver(const ip6_addr *src, const ip6_addr *dst, u32 scope, int bcast, const u8 *h, int ulen)
{
    u8 fam = ip6_is_v4(src) ? NET_FAM_V4 : NET_FAM_V6;
    u16 sport = get16(h), dport = get16(h + 2);
    udp_pcb *best = NULL;
    for (udp_pcb *u = udp_pcbs; u; u = u->next) {
        if (u->lport != dport || !(u->fam & fam)) continue;
        if (!ip6_unspec(&u->lip) && !ip6_eq(&u->lip, dst) && !bcast) continue;
        if (u->rport && (!ip6_eq(&u->rip, src) || u->rport != sport)) continue;
        best = u;
        if (u->rport) break;                              /* a connected socket wins */
    }
    if (!best) return fw_closed_port(IP_UDP, src, sport, dport) ? 0 : 1;   /* 1: dropped quietly (no port unreachable) */
    if (!fw_udp_in(src, sport, dport, best->app, best->sent || !best->app[0])) return 1;
    if (best->qbytes + ulen > UDP_QUEUE_MAX) return 1;
    udp_dgram *d = kmalloc(sizeof *d + (size_t)(ulen - 8));
    if (!d) return 1;
    d->next = NULL; d->src = *src; d->scope = scope; d->sport = sport; d->len = (u16)(ulen - 8);
    memcpy(d->data, h + 8, (size_t)(ulen - 8));
    if (best->qtail) best->qtail->next = d; else best->q = d;
    best->qtail = d;
    best->qbytes += d->len;
    return 1;
}

void udp_input(netif *nif, u32 src, u32 dst, const u8 *h, int len)
{
    if (len < 8) return;
    int ulen = get16(h + 4);
    if (ulen < 8 || ulen > len) { nif->rx_dropped++; return; }
    if (get16(h + 6) && csum_fold(csum_add(csum_pseudo(src, dst, IP_UDP, (u16)ulen), h, (size_t)ulen)) != 0) {
        nif->rx_dropped++;
        return;
    }
    ip6_addr s = ip6_from_v4(src), d = ip6_from_v4(dst);
    udp_deliver(&s, &d, 0, dst == 0xFFFFFFFF || (dst >> 28) == 0xE || (nif->ip && dst == (nif->ip | ~nif->mask)), h, ulen);
}

void udp_input6(netif *nif, const ip6_addr *src, const ip6_addr *dst, const u8 *h, int len, const u8 *pkt, int pktlen)
{
    if (len < 8) return;
    int ulen = get16(h + 4);
    if (ulen < 8 || ulen > len || !get16(h + 6) ||
        csum_fold(csum_add(csum_pseudo6(src, dst, (u32)ulen, IP_UDP), h, (size_t)ulen)) != 0) {
        nif->rx_dropped++;
        return;
    }
    u32 scope = ip6_is_ll(src) || ip6_is_ll(dst) || ip6_is_mcast(dst) ? (u32)nif->ifindex : 0;
    if (!udp_deliver(src, dst, scope, ip6_is_mcast(dst), h, ulen) && !ip6_is_mcast(dst))
        icmp6_error(nif, pkt, pktlen, 1, 4, 0);           /* port unreachable */
}
