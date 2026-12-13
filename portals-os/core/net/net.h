/*
 * net.h - the Portals Core network stack (IPv4), internal interface.
 *
 * Design (lwIP-like, but ours and small):
 *   - One big lock: every stack function runs with interrupts off
 *     (ng_lock), so a NIC interrupt or the timer tick can never see the
 *     stack half-way through an update. Blocking calls (connect, recv, DNS,
 *     ping) drop the lock while they wait (ng_wait) and poll again.
 *   - Packets are built back to front in an nbuf (one 1.6 KB buffer with
 *     headroom): each layer prepends its header, no copies between layers.
 *     Received frames are processed straight from the driver's buffer;
 *     data is copied once, into the socket's queue.
 *   - Addresses and ports are kept in host byte order; the get/put helpers
 *     below read and write the big-endian wire format.
 */
#ifndef PORTALS_NET_H
#define PORTALS_NET_H

#include "../drivers/net/kglue.h"

/* ---- error codes (negative return values; same numbers as Linux errno) -- */
#define NET_EAGAIN       (-11)
#define NET_ENOMEM       (-12)
#define NET_EINVAL       (-22)
#define NET_EMSGSIZE     (-90)
#define NET_EADDRINUSE   (-98)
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

/* ---- packet buffer ----------------------------------------------------- */
#define NB_SIZE     1600
#define NB_HEADROOM 64            /* Ethernet 14 + IPv4 20 + TCP 20 + options */
typedef struct {
    u8  buf[NB_SIZE];
    int off, len;                 /* the packet is buf[off .. off+len) */
} nbuf;
static inline void nb_init(nbuf *nb) { nb->off = NB_HEADROOM; nb->len = 0; }
static inline u8 *nb_data(nbuf *nb) { return nb->buf + nb->off; }
static inline u8 *nb_push(nbuf *nb, int n) { nb->off -= n; nb->len += n; return nb->buf + nb->off; }

/* ---- network interfaces ------------------------------------------------ */
#define NETIF_UP    1
#define NETIF_NOARP 2             /* loopback: no ARP, no real MAC */
#define NETIF_IRQ   4             /* the driver gets interrupts (else polled) */

struct dhcp_state;
typedef struct netif {
    char name[8];                 /* "eth0", "lo" */
    const char *driver;           /* "virtio-net", "e1000", ... */
    u8  mac[6];
    u16 mtu;
    u32 ip, mask, gw, dns;        /* 0 until configured */
    int flags;
    int  (*tx)(struct netif *nif, const void *frame, int len);   /* 0 or -1 (ring full) */
    void (*poll)(struct netif *nif);   /* hand every received frame to net_input */
    void *drv;                    /* the driver's own state */
    struct dhcp_state *dhcp;
    u32 rx_packets, tx_packets, rx_dropped, tx_dropped;
    struct netif *next;
} netif;

extern netif *net_ifs;            /* list of interfaces (lo first) */
extern int net_local_shortcut;    /* 1: traffic to our own address goes over lo (tests set 0) */

void   net_init(void);            /* loopback + the network thread; NIC drivers add the rest */
void   net_add_if(netif *nif);
netif *net_default_if(void);      /* first configured non-loopback interface */
void   net_input(netif *nif, const u8 *frame, int len);   /* drivers: one received frame */
void   net_poll(void);            /* drivers' receive queues + timers (the network thread's work) */
void   net_wait(void);            /* for blocked callers: poll, then sleep about 1 ms */

#define NET_LOCK()   u64 net_lock_flags_ = ng_lock()
#define NET_UNLOCK() ng_unlock(net_lock_flags_)

/* ---- Ethernet and ARP (eth.c) ------------------------------------------ */
#define ETH_IP  0x0800
#define ETH_ARP 0x0806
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

/* ---- UDP (udp.c) ------------------------------------------------------- */
typedef struct udp_dgram { struct udp_dgram *next; u32 src; u16 sport; u16 len; u8 data[]; } udp_dgram;
typedef struct udp_pcb {
    u32 lip, rip; u16 lport, rport;      /* rip/rport set: "connected" */
    udp_dgram *q, *qtail; int qbytes;    /* received datagrams */
    int err;
    struct udp_pcb *next;
} udp_pcb;
udp_pcb *udp_new(void);
int  udp_bind(udp_pcb *u, u32 ip, u16 port);
int  udp_connect(udp_pcb *u, u32 ip, u16 port);
int  udp_sendto(udp_pcb *u, const void *data, int len, u32 dst, u16 dport);
int  udp_recvfrom(udp_pcb *u, void *buf, int len, u32 *src, u16 *sport);   /* NET_EAGAIN if empty */
void udp_free(udp_pcb *u);
void udp_input(netif *nif, u32 src, u32 dst, const u8 *seg, int len);

/* ---- TCP (tcp.c) ------------------------------------------------------- */
enum { TCP_CLOSED, TCP_LISTEN, TCP_SYN_SENT, TCP_SYN_RCVD, TCP_ESTABLISHED, TCP_FIN_WAIT_1,
       TCP_FIN_WAIT_2, TCP_CLOSE_WAIT, TCP_CLOSING, TCP_LAST_ACK, TCP_TIME_WAIT };
extern const char *tcp_state_names[];
typedef struct tcp_seg { struct tcp_seg *next; u32 seq; int len; int fin; u8 data[]; } tcp_seg;
typedef struct tcp_pcb {
    int state;
    u32 lip, rip; u16 lport, rport;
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
    struct tcp_pcb *next, *qnext;
} tcp_pcb;

tcp_pcb *tcp_new(void);
int  tcp_bind(tcp_pcb *t, u32 ip, u16 port);
int  tcp_listen(tcp_pcb *t, int backlog);
tcp_pcb *tcp_accept(tcp_pcb *t);                  /* NULL if nobody is waiting */
int  tcp_connect(tcp_pcb *t, u32 ip, u16 port);   /* starts the handshake */
int  tcp_write(tcp_pcb *t, const void *data, int len);   /* bytes queued (0 if buffer full) or error */
int  tcp_read(tcp_pcb *t, void *buf, int len);    /* bytes; 0 = peer closed; NET_EAGAIN */
int  tcp_shutdown(tcp_pcb *t);                    /* send FIN after the queued data */
void tcp_close(tcp_pcb *t);                       /* shutdown + release (freed when finished) */
void tcp_abort(tcp_pcb *t);                       /* RST + release */
int  tcp_readable(tcp_pcb *t);                    /* data, EOF, error or a connection to accept */
int  tcp_writable(tcp_pcb *t);                    /* connected and room in the send buffer */
void tcp_input(netif *nif, u32 src, u32 dst, const u8 *seg, int len);
void tcp_tick(u64 now);
extern tcp_pcb *tcp_pcbs;
#define TCP_BUF_SIZE (64 * 1024)

/* ---- DHCP client (dhcp.c) and DNS resolver (dns.c) --------------------- */
void dhcp_start(netif *nif);
void dhcp_tick(u64 now);
int  dhcp_bound(netif *nif);
int  dns_resolve(const char *name, u32 *ip, int timeout_ms);   /* 0 or error */
void dns_set_server(u32 ip, u16 port);          /* overrides the DHCP-provided one; port 0 = 53 */
u32  dns_server(void);
int  dns_build_query(u8 *out, u16 id, const char *name);       /* wire format; returns length */
int  dns_parse_answer(const u8 *msg, int len, u16 id, u32 *ip, u32 *ttl);
int  dhcp_build(u8 *out, int type, const u8 mac[6], u32 xid, u32 ciaddr, u32 req_ip, u32 server);
int  dhcp_parse(const u8 *msg, int len, u32 xid, u32 *yiaddr, u32 *mask, u32 *gw, u32 *dns,
                u32 *server, u32 *lease);       /* returns the DHCP message type or -1 */

/* ---- small shell commands (nettest.c) ---------------------------------- */
int net_shell(const char *cmd, const char *args);   /* 1 if it was a network command */

#endif
