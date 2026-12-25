/*
 * net.h - the Portals Core network stack (IPv4 + IPv6), internal interface.
 *
 * Design (lwIP-like, but ours and small):
 *   - One big lock: every stack function runs with interrupts off
 *     (ng_lock), so a NIC interrupt or the timer tick can never see the
 *     stack half-way through an update. Blocking calls (connect, recv, DNS,
 *     ping) drop the lock while they wait (ng_wait) and poll again.
 *   - Packets are built back to front in an nbuf (one 1.7 KB buffer with
 *     headroom): each layer prepends its header, no copies between layers.
 *     Received frames are processed straight from the driver's buffer;
 *     data is copied once, into the socket's queue.
 *   - Addresses and ports are kept in host byte order; the get/put helpers
 *     below read and write the big-endian wire format.
 *   - Dual stack: IPv4 addresses are u32 inside IPv4 (ip.c, eth.c ARP);
 *     UDP, TCP, sockets and DNS use one 16-byte type (ip6_addr) for both,
 *     an IPv4 address as the v4-mapped ::ffff:a.b.c.d (RFC 4291 2.5.5.2).
 */
#ifndef PORTALS_NET_H
#define PORTALS_NET_H

#include "../drivers/net/kglue.h"

/* ---- error codes (negative return values; same numbers as Linux errno) -- */
#define NET_EAGAIN       (-11)
#define NET_ENOMEM       (-12)
#define NET_EINVAL       (-22)
#define NET_EMSGSIZE     (-90)
#define NET_EAFNOSUPPORT (-97)
#define NET_EADDRINUSE   (-98)
#define NET_EADDRNOTAVAIL (-99)
#define NET_ENETUNREACH  (-101)
#define NET_ECONNRESET   (-104)
#define NET_EISCONN      (-106)
#define NET_ENOTCONN     (-107)
#define NET_ETIMEDOUT    (-110)
#define NET_ECONNREFUSED (-111)
#define NET_EHOSTUNREACH (-113)
#define NET_EALREADY     (-114)
#define NET_EINPROGRESS  (-115)

/* ---- wire format helpers ----------------------------------------------- */
static inline u16 get16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static inline u32 get32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static inline void put16(u8 *p, u16 v) { p[0] = v >> 8; p[1] = (u8)v; }
static inline void put32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
#define IP4(a, b, c, d) ((u32)(a) << 24 | (u32)(b) << 16 | (u32)(c) << 8 | (u32)(d))
#define SEQ_LT(a, b)  ((int)((u32)(a) - (u32)(b)) < 0)
#define SEQ_LEQ(a, b) ((int)((u32)(a) - (u32)(b)) <= 0)
#define SEQ_GT(a, b)  SEQ_LT(b, a)
#define SEQ_GEQ(a, b) SEQ_LEQ(b, a)

u32  csum_add(u32 sum, const void *data, size_t len);  /* one's complement sum (no fold) */
u16  csum_fold(u32 sum);                               /* fold and invert */
u32  csum_pseudo(u32 src, u32 dst, u8 proto, u16 len); /* IPv4 pseudo header */
char *ip_str(u32 ip, char *buf);                       /* "10.0.2.15"; buf >= 16 bytes */
int  ip_parse(const char *s, u32 *ip);                 /* 1 if s is a dotted quad */

/* ---- IPv6 addresses (and IPv4 ones in v4-mapped form) ------------------- */
typedef struct { u8 b[16]; } ip6_addr;
#define IP6_STRLEN 48                                  /* text form incl. NUL, with room for "%n" */
static inline int ip6_eq(const ip6_addr *a, const ip6_addr *b) { return !memcmp(a->b, b->b, 16); }
static inline int ip6_is_any(const ip6_addr *a) { for (int i = 0; i < 16; i++) if (a->b[i]) return 0; return 1; }
static inline int ip6_is_v4(const ip6_addr *a)          /* ::ffff:0:0/96 */
{
    for (int i = 0; i < 10; i++) if (a->b[i]) return 0;
    return a->b[10] == 0xFF && a->b[11] == 0xFF;
}
static inline u32 ip6_v4(const ip6_addr *a) { return get32(a->b + 12); }
static inline ip6_addr ip6_from_v4(u32 ip)
{
    ip6_addr a = { { 0 } };
    a.b[10] = a.b[11] = 0xFF;
    put32(a.b + 12, ip);
    return a;
}
/* "any": :: or ::ffff:0.0.0.0 */
static inline int ip6_unspec(const ip6_addr *a) { return ip6_is_any(a) || (ip6_is_v4(a) && !ip6_v4(a)); }
static inline int ip6_is_mcast(const ip6_addr *a) { return a->b[0] == 0xFF; }
static inline int ip6_is_ll(const ip6_addr *a) { return a->b[0] == 0xFE && (a->b[1] & 0xC0) == 0x80; }
static inline int ip6_is_loopback(const ip6_addr *a) { for (int i = 0; i < 15; i++) if (a->b[i]) return 0; return a->b[15] == 1; }
int  ip6_scope(const ip6_addr *a);                     /* RFC 6724 3.1: 1, 2 link, 5 site, 14 global */
char *ip6_str(const ip6_addr *a, char *buf);           /* RFC 5952 text; buf >= IP6_STRLEN */
int  ip6_parse(const char *s, ip6_addr *a);            /* 1 if s is an IPv6 literal (no zone) */
int  ip6_parse_scoped(const char *s, ip6_addr *a, u32 *scope);   /* "fe80::1%2" too */
char *net_addr_str(const ip6_addr *a, char *buf);      /* v4-mapped as a dotted quad, else IPv6 text */
int  net_addr_parse(const char *s, ip6_addr *a);       /* either kind of literal */
u32  csum_pseudo6(const ip6_addr *src, const ip6_addr *dst, u32 len, u8 proto);
int  ip6_prefix_match(const ip6_addr *a, const ip6_addr *b, int bits);
int  ip6_common_prefix(const ip6_addr *a, const ip6_addr *b);   /* leading bits in common */
extern const ip6_addr ip6_any, ip6_all_nodes, ip6_all_routers, ip6_loopback;

/* ---- packet buffer ----------------------------------------------------- */
#define NB_SIZE     1700
#define NB_HEADROOM 160           /* Ethernet 14 + IPv6 40 + hop-by-hop 8 + fragment 8 + TCP 60 */
typedef struct {
    u8  buf[NB_SIZE];
    int off, len;                 /* the packet is buf[off .. off+len) */
} nbuf;
static inline void nb_init(nbuf *nb) { nb->off = NB_HEADROOM; nb->len = 0; }
static inline u8 *nb_data(nbuf *nb) { return nb->buf + nb->off; }
static inline u8 *nb_push(nbuf *nb, int n) { nb->off -= n; nb->len += n; return nb->buf + nb->off; }

/* ---- per-interface IPv6 state (ip6.c, nd6.c, dhcp6.c) ------------------- */
#define IP6_ADDRS    10
#define IP6_ROUTERS  4
#define IP6_PREFIXES 8
#define IP6_DNS      3
#define IP6_GROUPS   16
enum { A6_FREE, A6_TENTATIVE, A6_PREFERRED, A6_DEPRECATED, A6_DUPLICATE };
#define A6F_LINKLOCAL 1           /* fe80::/64 */
#define A6F_AUTOCONF  2           /* SLAAC from a router advertisement */
#define A6F_TEMPORARY 4           /* RFC 8981 temporary (privacy) address */
#define A6F_DHCP      8           /* DHCPv6 IA_NA */
#define A6F_STATIC    16          /* configured by hand / ::1 */
#define A6F_EUI64     32          /* interface id from the MAC (else RFC 7217 or random) */
#define IP6_FOREVER   (~0ull)

typedef struct {
    ip6_addr addr;
    u8  plen, state, flags;
    u8  dad_left;                 /* DAD: neighbour solicitations still to send */
    u8  dad_counter;              /* RFC 7217 DAD_Counter / RFC 8981 retries */
    u8  regen_done;               /* temporary: its successor exists */
    u64 valid_until, pref_until;  /* ms (ng_now_ms), IP6_FOREVER = infinite */
    u64 dad_at;                   /* next DAD step */
    u64 created;
} ip6_ifaddr;

typedef struct {
    ip6_addr addr; u64 until; int pref;       /* RFC 4191 preference: -1, 0, 1 */
} ip6_router;

struct dhcp6_state;
typedef struct ip6_if {
    int up, disabled;             /* disabled: our link-local address was a duplicate */
    ip6_ifaddr addr[IP6_ADDRS];
    ip6_router router[IP6_ROUTERS];
    struct { ip6_addr prefix; u8 plen; u64 until; } prefix[IP6_PREFIXES];
    struct { ip6_addr addr; u64 until; } rdnss[IP6_DNS];
    struct { char name[64]; u64 until; } dnssl[IP6_DNS];
    u32 mtu;                      /* link MTU for IPv6 (RA MTU option), 0 = the interface's */
    u8  hop_limit;                /* from the RA, default 64 */
    u8  ra_managed, ra_other;     /* M and O flags of the last RA */
    u8  ra_seen;
    u32 base_reachable, reachable, retrans;   /* ms (RFC 4861 6.3.2) */
    int rs_left; u64 rs_at;       /* router solicitations */
    ip6_addr group[IP6_GROUPS]; int ngroups;  /* joined multicast groups */
    int mld_left; u64 mld_at;     /* MLDv2 reports still to send (next tick at the earliest) */
    int mld_query;                /* the next one answers a query */
    ip6_addr mld_leave[4]; int mld_nleave;   /* groups left, not reported yet */
    struct dhcp6_state *dhcp6;
} ip6_if;

/* ---- network interfaces ------------------------------------------------ */
#define NETIF_UP    1
#define NETIF_NOARP 2             /* loopback: no ARP, no real MAC */
#define NETIF_IRQ   4             /* the driver gets interrupts (else polled) */
#define NETIF_MCAST_MAX 16

struct dhcp_state;
typedef struct netif {
    char name[8];                 /* "eth0", "lo" */
    const char *driver;           /* "virtio-net", "e1000", ... */
    u8  mac[6];
    u16 mtu;
    u32 ip, mask, gw, dns;        /* 0 until configured */
    int flags;
    int ifindex;                  /* 1, 2, ...: scope id of link-local addresses */
    int  (*tx)(struct netif *nif, const void *frame, int len);   /* 0 or -1 (ring full) */
    void (*poll)(struct netif *nif);   /* hand every received frame to net_input */
    /* Multicast reception: the stack keeps mcast[] (Ethernet group addresses
     * it wants) and calls set_rx_filter after a change; allmulti asks for
     * every multicast frame. NULL: the card takes all multicast anyway. */
    void (*set_rx_filter)(struct netif *nif);
    u8  mcast[NETIF_MCAST_MAX][6];
    int mcast_count, allmulti;
    void *drv;                    /* the driver's own state */
    struct dhcp_state *dhcp;
    ip6_if ip6;
    u32 rx_packets, tx_packets, rx_dropped, tx_dropped;
    struct netif *next;
} netif;

extern netif *net_ifs;            /* list of interfaces (lo first) */
extern int net_local_shortcut;    /* 1: traffic to our own address goes over lo (tests set 0) */
extern int net_ip6_enabled;       /* 0: interfaces added from now on get no IPv6 */

void   net_init(void);            /* loopback + the network thread; NIC drivers add the rest */
void   net_add_if(netif *nif);
netif *net_default_if(void);      /* first configured non-loopback interface */
netif *net_if_by_index(u32 ifindex);
void   net_input(netif *nif, const u8 *frame, int len);   /* drivers: one received frame */
void   net_poll(void);            /* drivers' receive queues + timers (the network thread's work) */
void   net_wait(void);            /* for blocked callers: poll, then sleep about 1 ms */
void   net_update_rx_filter(netif *nif);   /* rebuild nif->mcast from the IPv6 groups; tell the driver */

#define NET_LOCK()   u64 net_lock_flags_ = ng_lock()
#define NET_UNLOCK() ng_unlock(net_lock_flags_)

/* ---- Ethernet and ARP (eth.c) ------------------------------------------ */
#define ETH_IP  0x0800
#define ETH_ARP 0x0806
#define ETH_IP6 0x86DD
int  eth_send(netif *nif, const u8 dst[6], u16 type, nbuf *nb);
int  eth_output_ip(netif *nif, u32 next_hop, nbuf *nb);    /* resolves with ARP */
void eth_input(netif *nif, const u8 *frame, int len);
void arp_tick(u64 now);
int  arp_lookup(u32 ip, u8 mac[6]);                         /* 1 if cached */
void arp_announce(netif *nif);                              /* gratuitous ARP */

/* ---- IPv4 and ICMP (ip.c) ---------------------------------------------- */
#define IP_ICMP 1
#define IP_TCP  6
#define IP_UDP  17
netif *ip_route(u32 dst, u32 src, u32 *next_hop);
u32  ip_src_for(u32 dst);                                   /* our address toward dst */
int  ip_output(nbuf *nb, u32 src, u32 dst, u8 proto);       /* nb holds the transport packet */
void ip_input(netif *nif, const u8 *pkt, int len);
void ip_tick(u64 now);
int  net_ping(u32 dst, int size, int timeout_ms);           /* round trip ms, or <0 */
int  ip_is_local(u32 ip);

/* ---- IPv6 and ICMPv6 (ip6.c) ------------------------------------------- */
#define IP6_HOPOPT 0
#define IP6_ROUTING 43
#define IP6_FRAGMENT 44
#define IP6_ICMP 58
#define IP6_NONE 59
#define IP6_DSTOPT 60
#define IP6_MIN_MTU 1280
#define IP6F_RALERT 1             /* ip6_output_if: hop-by-hop router alert (MLD) */
netif *ip6_route(const ip6_addr *dst, const ip6_addr *src, u32 scope, ip6_addr *next_hop);
int  ip6_src_for(const ip6_addr *dst, u32 scope, ip6_addr *src);   /* 0 or NET_ENETUNREACH */
int  ip6_output(nbuf *nb, const ip6_addr *src, const ip6_addr *dst, u8 proto, u32 scope);
int  ip6_output_if(nbuf *nb, netif *nif, const ip6_addr *src, const ip6_addr *dst, u8 proto, int hlim, int flags);
void ip6_input(netif *nif, const u8 *pkt, int len);
void ip6_tick(u64 now);
u32  ip6_path_mtu(const ip6_addr *dst, u32 scope);
int  ip6_is_local(const ip6_addr *a);                       /* one of our addresses (not tentative) */
netif *ip6_addr_if(const ip6_addr *a);                      /* the interface that has it */
ip6_ifaddr *ip6_find_addr(netif *nif, const ip6_addr *a);
ip6_ifaddr *ip6_add_addr(netif *nif, const ip6_addr *a, int plen, int flags, u64 valid_ms, u64 pref_ms);   /* lifetimes in ms from now */
void ip6_del_addr(netif *nif, ip6_ifaddr *ia);
int  ip6_linklocal(netif *nif, ip6_addr *out);              /* 1 if it has a usable one */
void ip6_if_start(netif *nif);
void ip6_update_groups(netif *nif);                         /* recompute joined groups (+ MLD, NIC filter) */
int  icmp6_send(netif *nif, const ip6_addr *src, const ip6_addr *dst, int type, int code,
                const void *body, int len, int hlim);       /* body: after the 4-byte ICMP header */
void icmp6_error(netif *nif, const u8 *pkt, int len, int type, int code, u32 param);
int  net_ping6(const ip6_addr *dst, u32 scope, int size, int timeout_ms);   /* ms, or <0 */
int  net_ping_addr(const ip6_addr *dst, u32 scope, int size, int timeout_ms);   /* either family */
void net_sort_dest(ip6_addr *list, int n);                  /* RFC 6724 destination ordering */
void ip6_mcast_mac(const ip6_addr *a, u8 mac[6]);           /* 33:33 + low 32 bits */
void ip6_solicited_node(const ip6_addr *a, ip6_addr *out);  /* ff02::1:ffXX:XXXX */
void ip6_reass_tick(u64 now);
void mld_input(netif *nif, const ip6_addr *src, const u8 *p, int len);
void mld_tick(netif *nif, u64 now);
extern int ip6_dad_transmits;                               /* DupAddrDetectTransmits (1) */

/* ---- Neighbor Discovery and SLAAC (nd6.c) ------------------------------- */
enum { ND_NONE, ND_INCOMPLETE, ND_REACHABLE, ND_STALE, ND_DELAY, ND_PROBE };
extern const char *nd_state_names[];
typedef struct {
    ip6_addr ip; u8 mac[6];
    int state, probes, router;
    netif *nif;
    u64 timer;                    /* INCOMPLETE/PROBE: next NS; REACHABLE: until; DELAY: until */
    nbuf *q[3]; int nq;           /* waiting for resolution */
} nd_entry;
#define ND_ENTRIES 32
extern nd_entry nd_cache[ND_ENTRIES];
extern int ip6_iid_mode;          /* 0 EUI-64, 1 RFC 7217 stable privacy (default) */
extern int ip6_use_temporary;     /* RFC 8981 temporary addresses (default on, like Windows) */
extern u8  ip6_secret[16];        /* RFC 7217 secret key */
int  nd6_output(netif *nif, const ip6_addr *next_hop, const ip6_addr *src, nbuf *nb);
void nd6_input(netif *nif, const ip6_addr *src, const ip6_addr *dst, int hlim, const u8 *p, int len);
void nd6_tick(u64 now);
void nd6_dad_ns(netif *nif, const ip6_addr *target);
void nd6_send_rs(netif *nif);
void nd6_confirm(const ip6_addr *dst, u32 scope);           /* upper-layer reachability hint */
nd_entry *nd6_lookup(const ip6_addr *ip, netif *nif);
void nd6_dad_failed(netif *nif, ip6_ifaddr *ia);
void nd6_addr_ready(netif *nif, ip6_ifaddr *ia);
int  slaac_iid(netif *nif, const ip6_addr *prefix, int mode, int counter, u8 iid[8]);   /* mode 0 EUI-64, 1 stable, 2 random */
void nd6_ra_input(netif *nif, const ip6_addr *src, const u8 *p, int len);
void sha256(const void *data, size_t len, u8 out[32]);

/* ---- UDP (udp.c) ------------------------------------------------------- */
#define NET_FAM_V4 1
#define NET_FAM_V6 2
typedef struct udp_dgram { struct udp_dgram *next; ip6_addr src; u32 scope; u16 sport; u16 len; u8 data[]; } udp_dgram;
typedef struct udp_pcb {
    ip6_addr lip, rip; u16 lport, rport; /* rport set: "connected"; v4 as ::ffff:a.b.c.d, lip :: = any */
    u32 scope;                           /* interface of a link-local rip */
    u8 fam;                              /* NET_FAM_V4 | NET_FAM_V6: which IP versions it takes */
    udp_dgram *q, *qtail; int qbytes;    /* received datagrams */
    int err;
    u8 sent;                             /* firewall: it sent something (answers to it are "related") */
    char app[24];                        /* firewall: the program that bound it ("" = the kernel) */
    struct udp_pcb *next;
} udp_pcb;
udp_pcb *udp_new(void);
int  udp_bind(udp_pcb *u, u32 ip, u16 port);
int  udp_bind6(udp_pcb *u, const ip6_addr *ip, u16 port);         /* ip NULL or ::: any */
int  udp_connect(udp_pcb *u, u32 ip, u16 port);
int  udp_connect6(udp_pcb *u, const ip6_addr *ip, u16 port, u32 scope);
int  udp_sendto(udp_pcb *u, const void *data, int len, u32 dst, u16 dport);
int  udp_sendto6(udp_pcb *u, const void *data, int len, const ip6_addr *dst, u16 dport, u32 scope);   /* dst NULL: connected */
int  udp_recvfrom(udp_pcb *u, void *buf, int len, u32 *src, u16 *sport);   /* NET_EAGAIN if empty */
int  udp_recvfrom6(udp_pcb *u, void *buf, int len, ip6_addr *src, u16 *sport, u32 *scope);
void udp_free(udp_pcb *u);
void udp_input(netif *nif, u32 src, u32 dst, const u8 *seg, int len);
void udp_input6(netif *nif, const ip6_addr *src, const ip6_addr *dst, const u8 *seg, int len, const u8 *pkt, int pktlen);

/* ---- TCP (tcp.c) ------------------------------------------------------- */
enum { TCP_CLOSED, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RCVD, TCP_ESTABLISHED, TCP_FIN_WAIT_1,
       TCP_FIN_WAIT_2, TCP_CLOSE_WAIT, TCP_CLOSING, TCP_LAST_ACK, TCP_TIME_WAIT };
extern const char *tcp_state_names[];
typedef struct tcp_seg { struct tcp_seg *next; u32 seq; int len; int fin; u8 data[]; } tcp_seg;
typedef struct tcp_pcb {
    int state;
    ip6_addr lip, rip; u16 lport, rport; /* v4 as ::ffff:a.b.c.d; lip :: = any */
    u32 scope;                            /* interface of a link-local peer */
    u8 fam;                               /* listening/binding: NET_FAM_V4 | NET_FAM_V6 */
    /* send side: sbuf holds the bytes from snd_una on (unacknowledged + unsent) */
    u32 iss, snd_una, snd_nxt, snd_max, snd_wnd, snd_wl1, snd_wl2;
    u8 *sbuf; u32 sbuf_size, sbuf_head, sbuf_len;
    u16 mss;                              /* largest segment the peer accepts */
    u8  snd_scale, ws_ok;                 /* window scaling (RFC 7323): the peer's shift; ours is 0 */
    u32 cwnd, ssthresh;
    int fin_queued, fin_sent;             /* close() asked for a FIN / it is in flight */
    /* receive side: rbuf holds in-order bytes not yet read by the program */
    u32 irs, rcv_nxt, rcv_adv;
    u8 *rbuf; u32 rbuf_size, rbuf_head, rbuf_len;
    tcp_seg *ooo;                         /* out-of-order segments, sorted */
    int ooo_count, fin_rcvd;
    /* timers (milliseconds) */
    u32 rto, srtt, rttvar;                /* srtt/rttvar scaled by 8 / 4 */
    u64 rtx_at, tw_at, rtt_start;         /* 0 = not running */
    u32 rtt_seq; int timing, retries, dupacks;
    /* listening */
    struct tcp_pcb *parent, *acceptq;    /* children waiting for accept() */
    int backlog, pending;
    int err;                              /* NET_ECONNRESET, ... once the connection failed */
    int app_closed;                       /* the program let go: free when done */
    char app[24];                         /* firewall: the program that listens ("" = the kernel) */
    struct tcp_pcb *next, *qnext;
} tcp_pcb;

tcp_pcb *tcp_new(void);
int  tcp_bind(tcp_pcb *t, u32 ip, u16 port);
int  tcp_bind6(tcp_pcb *t, const ip6_addr *ip, u16 port);         /* ip NULL or ::: any */
int  tcp_listen(tcp_pcb *t, int backlog);
tcp_pcb *tcp_accept(tcp_pcb *t);                  /* NULL if nobody is waiting */
int  tcp_connect(tcp_pcb *t, u32 ip, u16 port);   /* starts the handshake */
int  tcp_connect6(tcp_pcb *t, const ip6_addr *ip, u16 port, u32 scope);
int  tcp_write(tcp_pcb *t, const void *data, int len);   /* bytes queued (0 if buffer full) or error */
#define NET_PEEK 0x40000000                      /* in len of tcp_read, udp_recvfrom6, sock_recv*: look, take nothing */
int  tcp_read(tcp_pcb *t, void *buf, int len);    /* bytes; 0 = peer closed; NET_EAGAIN */
int  tcp_shutdown(tcp_pcb *t);                    /* send FIN after the queued data */
void tcp_close(tcp_pcb *t);                       /* shutdown + release (freed when finished) */
void tcp_abort(tcp_pcb *t);                       /* RST + release */
int  tcp_readable(tcp_pcb *t);                    /* data, EOF, error or a connection to accept */
int  tcp_writable(tcp_pcb *t);                    /* connected and room in the send buffer */
void tcp_input(netif *nif, u32 src, u32 dst, const u8 *seg, int len);
void tcp_input6(netif *nif, const ip6_addr *src, const ip6_addr *dst, const u8 *seg, int len);
void tcp_icmp6(const ip6_addr *rip, u16 lport, u16 rport, int type, int code);   /* ICMPv6 error about our segment */
void tcp_tick(u64 now);
extern tcp_pcb *tcp_pcbs;
#define TCP_BUF_SIZE (64 * 1024)

/* ---- DHCP clients (dhcp.c, dhcp6.c) and DNS resolver (dns.c) ----------- */
void dhcp_start(netif *nif);
void dhcp_tick(u64 now);
int  dhcp_bound(netif *nif);
int  dhcp_build(u8 *out, int type, const u8 mac[6], u32 xid, u32 ciaddr, u32 req_ip, u32 server);
int  dhcp_parse(const u8 *msg, int len, u32 xid, u32 *yiaddr, u32 *mask, u32 *gw, u32 *dns,
                u32 *server, u32 *lease);       /* returns the DHCP message type or -1 */

/* DHCPv6 (RFC 8415): stateless (Information-request) or stateful (IA_NA). */
#define DHCP6_SOLICIT 1
#define DHCP6_ADVERTISE 2
#define DHCP6_REQUEST 3
#define DHCP6_RENEW 5
#define DHCP6_REBIND 6
#define DHCP6_REPLY 7
#define DHCP6_RELEASE 8
#define DHCP6_DECLINE 9
#define DHCP6_INFO_REQUEST 11
typedef struct {
    int type; u32 xid;
    u8 server_id[130]; int server_id_len;      /* option 2, as received */
    int has_client_id, status;                 /* status: option 13 (0 = success) */
    int has_ia; u32 iaid, t1, t2;              /* IA_NA */
    ip6_addr addr; u32 pref, valid; int has_addr, addr_status;
    ip6_addr dns[IP6_DNS]; int ndns;           /* option 23 */
    char domain[64];                           /* option 24 (first) */
    int preference;                            /* option 7 */
    int rapid_commit;
} dhcp6_msg;
int  dhcp6_duid(const u8 mac[6], int llt, u32 time2000, u8 *out);   /* DUID-LL (3) or DUID-LLT (1); length */
int  dhcp6_build(u8 *out, int type, u32 xid, const u8 *duid, int duid_len, u16 elapsed_cs,
                 const dhcp6_msg *server /* server id, IA address to request; or NULL */, u32 iaid);
int  dhcp6_parse(const u8 *msg, int len, dhcp6_msg *m);    /* 0, or -1 if malformed */
void dhcp6_start(netif *nif, int stateful);                 /* from the RA's M / O flags */
void dhcp6_tick(u64 now);
void dhcp6_addr_failed(netif *nif, const ip6_addr *a);     /* DAD found the leased address in use */
extern int dhcp6_use_llt;                                   /* 1: DUID-LLT, 0: DUID-LL (default) */
const char *dhcp6_state_name(netif *nif);                   /* NULL if DHCPv6 never started there */

int  dns_resolve(const char *name, u32 *ip, int timeout_ms);   /* A record; 0 or error */
int  dns_resolve6(const char *name, ip6_addr *ip, int timeout_ms);   /* AAAA */
int  dns_lookup(const char *name, int family, ip6_addr *out, int max, int timeout_ms);
                                                /* family 0 (both), 4 or 6: count > 0 (RFC 6724 order) or error */
void dns_set_server(u32 ip, u16 port);          /* overrides the DHCP-provided one; port 0 = 53 */
void dns_set_server6(const ip6_addr *a, u16 port);   /* the same for either family (NULL: back to automatic) */
u32  dns_server(void);                          /* IPv4 server in use, or 0 */
int  dns_servers(ip6_addr *out, int max);       /* every candidate, the override first */
u16  dns_server_port(void);
void dns_flush(void);
int  dns_build_query(u8 *out, u16 id, const char *name);       /* A query; returns length */
int  dns_build_query_type(u8 *out, u16 id, const char *name, u16 qtype);
int  dns_parse_answer(const u8 *msg, int len, u16 id, u32 *ip, u32 *ttl);
int  dns_parse_answers(const u8 *msg, int len, u16 id, u16 qtype, ip6_addr *out, int max, int *count, u32 *ttl);
#define DNS_A    1
#define DNS_AAAA 28

/* ---- inbound packet filter (fw.c; rules and state: sock_sys.h) -------- */
extern int fw_enabled;
int  fw_tcp_syn(const ip6_addr *src, u16 sport, u16 dport, const char *app);   /* 1: let the SYN in */
int  fw_udp_in(const ip6_addr *src, u16 sport, u16 dport, const char *app, int related);
int  fw_closed_port(u8 proto, const ip6_addr *src, u16 sport, u16 dport);     /* 1: answer with RST / unreachable */
void fw_listen_notice(u8 proto, u16 port, const char *app);

/* ---- small shell commands (nettest.c) ---------------------------------- */
int net_shell(const char *cmd, const char *args);   /* 1 if it was a network command */

#endif
