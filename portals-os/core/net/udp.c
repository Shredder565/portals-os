/*
 * udp.c - UDP (RFC 768). Each socket keeps a queue of received datagrams
 * (up to 64 KB of them; more are dropped, as UDP allows).
 */
#include "net.h"

#define UDP_QUEUE_MAX (64 * 1024)
static udp_pcb *udp_pcbs;
static u16 udp_next_port = 49152;

static int port_used(u16 port, u32 ip)
{
    for (udp_pcb *u = udp_pcbs; u; u = u->next)
        if (u->lport == port && (!u->lip || !ip || u->lip == ip)) return 1;
    return 0;
}

udp_pcb *udp_new(void)
{
    udp_pcb *u = kmalloc(sizeof *u);
    if (!u) return NULL;
    memset(u, 0, sizeof *u);
    NET_LOCK();
    u->next = udp_pcbs;
    udp_pcbs = u;
    NET_UNLOCK();
    return u;
}

int udp_bind(udp_pcb *u, u32 ip, u16 port)
{
    NET_LOCK();
    int r = 0;
    if (!port) {
        for (int i = 0; i < 16384 && !port; i++) {
            u16 p = udp_next_port++;
            if (udp_next_port < 49152) udp_next_port = 49152;
            if (!port_used(p, ip)) port = p;
        }
    } else if (port_used(port, ip)) r = NET_EADDRINUSE;
    if (!r) { u->lip = ip; u->lport = port; }
    NET_UNLOCK();
    return r;
}

int udp_connect(udp_pcb *u, u32 ip, u16 port)
{
    if (!u->lport) { int r = udp_bind(u, 0, 0); if (r) return r; }
    u->rip = ip; u->rport = port;
    return 0;
}

int udp_sendto(udp_pcb *u, const void *data, int len, u32 dst, u16 dport)
{
    if (!dst) { dst = u->rip; dport = u->rport; }
    if (!dst || !dport) return NET_ENOTCONN;
    if (len < 0 || len > NB_SIZE - NB_HEADROOM - 8 - 20) return NET_EMSGSIZE;
    if (!u->lport) { int r = udp_bind(u, 0, 0); if (r) return r; }
    nbuf nb;
    nb_init(&nb);
    memcpy(nb_data(&nb) + 8, data, (size_t)len);
    nb.len = len + 8;
    NET_LOCK();
    u32 src = u->lip ? u->lip : ip_src_for(dst);
    u8 *h = nb_data(&nb);
    put16(h, u->lport); put16(h + 2, dport); put16(h + 4, (u16)nb.len); put16(h + 6, 0);
    u16 c = csum_fold(csum_add(csum_pseudo(src, dst, IP_UDP, (u16)nb.len), h, (size_t)nb.len));
    put16(h + 6, c ? c : 0xFFFF);
    int r = ip_output(&nb, src, dst, IP_UDP);
    NET_UNLOCK();
    return r < 0 ? r : len;
}

int udp_recvfrom(udp_pcb *u, void *buf, int len, u32 *src, u16 *sport)
{
    NET_LOCK();
    udp_dgram *d = u->q;
    if (!d) { NET_UNLOCK(); return NET_EAGAIN; }
    u->q = d->next;
    if (!u->q) u->qtail = NULL;
    u->qbytes -= d->len;
    NET_UNLOCK();
    int n = d->len < len ? d->len : len;                  /* the rest of a long datagram is lost */
    memcpy(buf, d->data, (size_t)n);
    if (src) *src = d->src;
    if (sport) *sport = d->sport;
    kfree(d);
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

void udp_input(netif *nif, u32 src, u32 dst, const u8 *h, int len)
{
    if (len < 8) return;
    int ulen = get16(h + 4);
    if (ulen < 8 || ulen > len) { nif->rx_dropped++; return; }
    if (get16(h + 6) && csum_fold(csum_add(csum_pseudo(src, dst, IP_UDP, (u16)ulen), h, (size_t)ulen)) != 0) {
        nif->rx_dropped++;
        return;
    }
    u16 sport = get16(h), dport = get16(h + 2);
    udp_pcb *best = NULL;
    for (udp_pcb *u = udp_pcbs; u; u = u->next) {
        if (u->lport != dport) continue;
        if (u->lip && u->lip != dst && dst != 0xFFFFFFFF) continue;
        if (u->rport && (u->rip != src || u->rport != sport)) continue;
        best = u;
        if (u->rport) break;                              /* a connected socket wins */
    }
    if (!best || best->qbytes + ulen > UDP_QUEUE_MAX) return;
    udp_dgram *d = kmalloc(sizeof *d + (size_t)(ulen - 8));
    if (!d) return;
    d->next = NULL; d->src = src; d->sport = sport; d->len = (u16)(ulen - 8);
    memcpy(d->data, h + 8, (size_t)(ulen - 8));
    if (best->qtail) best->qtail->next = d; else best->q = d;
    best->qtail = d;
    best->qbytes += d->len;
}
