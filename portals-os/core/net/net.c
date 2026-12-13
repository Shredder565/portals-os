/*
 * net.c - the stack's core: interfaces, the loopback device, polling,
 * timers and checksums.
 */
#include "net.h"

netif *net_ifs;
int net_local_shortcut = 1;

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
    netif **pp = &net_ifs;
    while (*pp) pp = &(*pp)->next;
    *pp = nif;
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
