/*
 * dhcp.c - DHCPv4 client (RFC 2131/2132).
 *
 * INIT -> DISCOVER -> (OFFER) -> REQUEST -> (ACK) -> BOUND.
 * At T1 (half the lease) we renew with the server directly, at T2 (7/8)
 * with anyone (broadcast); when the lease runs out the address is dropped
 * and we start over. Lost messages are sent again after 2, 4, 8, 16 s.
 */
#include "net.h"

enum { D_INIT, D_SELECTING, D_REQUESTING, D_BOUND, D_RENEWING, D_REBINDING };
#define MAGIC 0x63825363u

typedef struct dhcp_state {
    int state, tries;
    u32 xid, offered, server, lease;
    u64 next_at, t1_at, t2_at, end_at;
} dhcp_state;

static udp_pcb *dhcp_pcb;
extern netif *ip_bcast_if;

/* ---- message format ----------------------------------------------------- */
int dhcp_build(u8 *m, int type, const u8 mac[6], u32 xid, u32 ciaddr, u32 req_ip, u32 server)
{
    memset(m, 0, 300);
    m[0] = 1; m[1] = 1; m[2] = 6;                       /* BOOTREQUEST, Ethernet */
    put32(m + 4, xid);
    if (!ciaddr) put16(m + 10, 0x8000);                 /* we have no address: please broadcast */
    put32(m + 12, ciaddr);
    memcpy(m + 28, mac, 6);
    put32(m + 236, MAGIC);
    u8 *o = m + 240;
    *o++ = 53; *o++ = 1; *o++ = (u8)type;
    *o++ = 61; *o++ = 7; *o++ = 1; memcpy(o, mac, 6); o += 6;    /* client id */
    if (req_ip) { *o++ = 50; *o++ = 4; put32(o, req_ip); o += 4; }
    if (server) { *o++ = 54; *o++ = 4; put32(o, server); o += 4; }
    *o++ = 12; *o++ = 7; memcpy(o, "portals", 7); o += 7;          /* host name */
    *o++ = 55; *o++ = 6; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51; *o++ = 58; *o++ = 59;
    *o++ = 255;
    int len = (int)(o - m);
    return len < 300 ? 300 : len;                       /* BOOTP minimum */
}

int dhcp_parse(const u8 *m, int len, u32 xid, u32 *yiaddr, u32 *mask, u32 *gw, u32 *dns, u32 *server, u32 *lease)
{
    if (len < 240 || m[0] != 2 || get32(m + 4) != xid || get32(m + 236) != MAGIC) return -1;
    int type = -1;
    *yiaddr = get32(m + 16);
    *mask = *gw = *dns = *server = *lease = 0;
    for (int i = 240; i < len; ) {
        u8 code = m[i];
        if (code == 255) break;
        if (code == 0) { i++; continue; }
        if (i + 2 > len || i + 2 + m[i + 1] > len) break;
        const u8 *v = m + i + 2;
        int n = m[i + 1];
        if (code == 53 && n >= 1) type = v[0];
        if (code == 1 && n >= 4) *mask = get32(v);
        if (code == 3 && n >= 4) *gw = get32(v);
        if (code == 6 && n >= 4) *dns = get32(v);
        if (code == 54 && n >= 4) *server = get32(v);
        if (code == 51 && n >= 4) *lease = get32(v);
        i += 2 + n;
    }
    return type;
}

/* ---- the client ---------------------------------------------------------- */
static void send_msg(netif *nif, int type)
{
    dhcp_state *d = nif->dhcp;
    u8 m[400];
    int unicast = d->state == D_RENEWING;
    int len = dhcp_build(m, type, nif->mac, d->xid,
                         (d->state >= D_BOUND) ? nif->ip : 0,
                         d->state == D_REQUESTING ? d->offered : 0,
                         d->state == D_REQUESTING ? d->server : 0);
    ip_bcast_if = nif;
    udp_sendto(dhcp_pcb, m, len, unicast ? d->server : 0xFFFFFFFF, 67);
    ip_bcast_if = NULL;
}

static void retry_later(dhcp_state *d, u64 now)
{
    int t = 2000 << (d->tries < 3 ? d->tries : 3);       /* 2, 4, 8, 16 s */
    d->tries++;
    d->next_at = now + (u64)t + ng_random() % 1000;
}

static void restart(netif *nif, u64 now)
{
    dhcp_state *d = nif->dhcp;
    d->state = D_SELECTING;
    d->xid = ng_random();
    d->tries = 0;
    send_msg(nif, 1);                                   /* DHCPDISCOVER */
    retry_later(d, now);
}

void dhcp_start(netif *nif)
{
    if (!dhcp_pcb) {
        dhcp_pcb = udp_new();
        if (!dhcp_pcb || udp_bind(dhcp_pcb, 0, 68) < 0) return;
    }
    if (!nif->dhcp) nif->dhcp = kmalloc(sizeof(dhcp_state));
    if (!nif->dhcp) return;
    memset(nif->dhcp, 0, sizeof(dhcp_state));
    restart(nif, ng_now_ms());
}

int dhcp_bound(netif *nif) { return nif->dhcp && nif->dhcp->state >= D_BOUND; }

static void got_reply(netif *nif, const u8 *m, int len, u64 now)
{
    dhcp_state *d = nif->dhcp;
    u32 yi, mask, gw, dns, server, lease;
    int type = dhcp_parse(m, len, d->xid, &yi, &mask, &gw, &dns, &server, &lease);
    if (type == 2 && d->state == D_SELECTING) {                         /* OFFER */
        d->offered = yi;
        d->server = server;
        d->state = D_REQUESTING;
        d->tries = 0;
        send_msg(nif, 3);                                               /* REQUEST */
        retry_later(d, now);
    } else if (type == 5 && d->state >= D_REQUESTING) {                 /* ACK */
        char a[16], b[16], c[16];
        int fresh = nif->ip != yi;
        nif->ip = yi;
        nif->mask = mask ? mask : IP4(255, 255, 255, 0);
        nif->gw = gw;
        nif->dns = dns;
        if (server) d->server = server;
        d->lease = lease ? lease : 3600;
        if (d->lease == 0xFFFFFFFF) d->lease = 0x7FFFFFFF / 1000;      /* "infinite" */
        d->state = D_BOUND;
        d->tries = 0;
        d->t1_at = now + (u64)d->lease * 500;
        d->t2_at = now + (u64)d->lease * 875;
        d->end_at = now + (u64)d->lease * 1000;
        d->next_at = d->t1_at;
        if (fresh) {
            int bits = 0;
            for (u32 x = nif->mask; x; x <<= 1) bits++;
            kprintf("[net] %s: DHCP lease %s/%d, gateway %s, DNS %s, %u s\n", nif->name,
                    ip_str(yi, a), bits, ip_str(gw, b), ip_str(dns, c), d->lease);
            arp_announce(nif);
        }
    } else if (type == 6 && d->state >= D_REQUESTING) {                 /* NAK */
        nif->ip = 0;
        restart(nif, now);
    }
}

void dhcp_tick(u64 now)
{
    if (!dhcp_pcb) return;
    u8 m[1500];
    int len;
    while ((len = udp_recvfrom(dhcp_pcb, m, sizeof m, NULL, NULL)) >= 0)
        for (netif *n = net_ifs; n; n = n->next)
            if (n->dhcp && len >= 34 && memcmp(m + 28, n->mac, 6) == 0) got_reply(n, m, len, now);
    for (netif *n = net_ifs; n; n = n->next) {
        dhcp_state *d = n->dhcp;
        if (!d || now < d->next_at) continue;
        switch (d->state) {
        case D_SELECTING:
            if (d->tries >= 6) { restart(n, now); break; }
            send_msg(n, 1); retry_later(d, now); break;
        case D_REQUESTING:
            if (d->tries >= 4) { restart(n, now); break; }
            send_msg(n, 3); retry_later(d, now); break;
        case D_BOUND:
            d->state = D_RENEWING;                                      /* T1 */
            /* fall through */
        case D_RENEWING:
        case D_REBINDING:
            if (now >= d->end_at) {                                     /* lease gone */
                kprintf("[net] %s: DHCP lease expired\n", n->name);
                n->ip = 0;
                restart(n, now);
                break;
            }
            if (now >= d->t2_at) d->state = D_REBINDING;
            d->xid = ng_random();
            send_msg(n, 3);
            u64 left = (d->state == D_RENEWING ? d->t2_at : d->end_at) - now;
            d->next_at = now + (left / 2 > 60000 ? left / 2 : 60000);    /* RFC 2131 4.4.5 */
            break;
        }
    }
}
