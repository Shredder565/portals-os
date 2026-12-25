/*
 * sock.c - the kernel socket API (see sock.h) on top of tcp.c and udp.c,
 * for AF_INET and AF_INET6 sockets.
 */
#include "sock.h"

typedef struct {
    int used, type, nonblock, connecting;      /* used: 0 free, -1 being set up or closed, 1 open */
    int af, v6only;
    int rcv_timeout, snd_timeout;           /* ms; 0 = forever */
    void *owner;
    tcp_pcb *tcp;
    udp_pcb *udp;
} sock_t;

static sock_t socks[SOCK_MAX];

/* the thread asks for an attempt that must not wait (drivers/net/sockobj.c: overlapped requests) */
int ng_nowait(void) __attribute__((weak));
#define NONBLOCK(k) ((k)->nonblock || (ng_nowait && ng_nowait()))

static sock_t *get(int s) { return (s >= 0 && s < SOCK_MAX && socks[s].used == 1) ? &socks[s] : NULL; }
int sock_valid(int s) { return get(s) != NULL; }
void *sock_owner(int s) { sock_t *k = get(s); return k ? k->owner : NULL; }

/* A free slot, already marked used (by -1: not valid until the caller sets used = 1). */
static int new_slot(void)
{
    NET_LOCK();
    int r = -1;
    for (int i = 0; i < SOCK_MAX && r < 0; i++)
        if (!socks[i].used) { memset(&socks[i], 0, sizeof socks[i]); socks[i].used = -1; r = i; }
    NET_UNLOCK();
    return r;
}

static u8 fam_of(sock_t *k) { return k->af == NET_AF_INET ? NET_FAM_V4 : k->v6only ? NET_FAM_V6 : NET_FAM_V4 | NET_FAM_V6; }

static void set_fam(sock_t *k)
{
    if (k->tcp && !k->tcp->lport) k->tcp->fam = fam_of(k);
    if (k->udp && !k->udp->lport) k->udp->fam = fam_of(k);
}

int sock_socket_af(int af, int type, void *owner)
{
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return NET_EINVAL;
    if (af != NET_AF_INET && af != NET_AF_INET6) return NET_EAFNOSUPPORT;
    int s = new_slot();
    if (s < 0) return NET_ENOMEM;
    sock_t *k = &socks[s];
    if (type == SOCK_STREAM) k->tcp = tcp_new(); else k->udp = udp_new();
    if (!k->tcp && !k->udp) { k->used = 0; return NET_ENOMEM; }
    k->af = af;
    k->v6only = af == NET_AF_INET6;                       /* Windows: IPV6_V6ONLY is on by default */
    set_fam(k);
    k->used = 1;
    k->type = type;
    k->owner = owner;
    return s;
}

int sock_socket(int type, void *owner) { return sock_socket_af(NET_AF_INET, type, owner); }

/* A caller's address -> the stack's (v4-mapped for IPv4); checks the family. */
static int in_addr(sock_t *k, const net_sockaddr *a, ip6_addr *ip)
{
    if (!a || a->family != k->af) return NET_EAFNOSUPPORT;
    *ip = a->addr;
    if (k->af == NET_AF_INET) {
        if (!ip6_is_v4(ip)) *ip = ip6_from_v4(ip6_v4(ip));
        return 0;
    }
    if (ip6_is_v4(ip) && k->v6only) return NET_EINVAL;
    return 0;
}

static void out_addr(sock_t *k, const ip6_addr *ip, u16 port, u32 scope, net_sockaddr *a)
{
    if (!a) return;
    memset(a, 0, sizeof *a);
    a->family = (u16)k->af;
    a->port = port;
    a->addr = ip6_unspec(ip) ? (k->af == NET_AF_INET ? ip6_from_v4(0) : ip6_any) : *ip;
    if (k->af == NET_AF_INET6 && !ip6_is_v4(ip) && (ip6_is_ll(ip) || ip6_is_mcast(ip))) a->scope = scope;
}

static net_sockaddr v4(u32 ip, u16 port)
{
    net_sockaddr a = { NET_AF_INET, port, 0, ip6_from_v4(ip) };
    return a;
}

/* the firewall knows sockets by the program that owns them ("" for the kernel's) */
static void tag_app(sock_t *k, char *app, size_t max)
{
    if (!k->owner) return;
    const char *n = ng_process_name();
    size_t i = 0;
    for (; n && n[i] && i < max - 1; i++) app[i] = n[i];
    app[i] = 0;
}

int sock_bind_sa(int s, const net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    ip6_addr ip;
    int r = in_addr(k, a, &ip);
    if (r) return r;
    set_fam(k);
    if (k->tcp) return tcp_bind6(k->tcp, &ip, a->port);
    tag_app(k, k->udp->app, sizeof k->udp->app);
    r = udp_bind6(k->udp, &ip, a->port);
    if (!r && k->owner && !ip6_is_loopback(&ip) && !(ip6_is_v4(&ip) && (ip6_v4(&ip) >> 24) == 127))
        fw_listen_notice(IP_UDP, k->udp->lport, k->udp->app);
    return r;
}

int sock_bind(int s, u32 ip, u16 port) { net_sockaddr a = v4(ip, port); return sock_bind_sa(s, &a); }

int sock_listen(int s, int backlog)
{
    sock_t *k = get(s);
    if (!k || !k->tcp) return NET_EINVAL;
    set_fam(k);
    if (!k->tcp->lport) { int r = tcp_bind6(k->tcp, NULL, 0); if (r) return r; }
    tag_app(k, k->tcp->app, sizeof k->tcp->app);
    int r = tcp_listen(k->tcp, backlog);
    if (!r && k->owner && !ip6_is_loopback(&k->tcp->lip) && !(ip6_is_v4(&k->tcp->lip) && (ip6_v4(&k->tcp->lip) >> 24) == 127))
        fw_listen_notice(IP_TCP, k->tcp->lport, k->tcp->app);
    return r;
}

/* Wait until ready() or the timeout (0 = forever); NET_EAGAIN / NET_ETIMEDOUT otherwise. */
static int wait_for(sock_t *k, int (*ready)(sock_t *), int timeout_ms)
{
    if (ready(k)) return 0;
    if (NONBLOCK(k)) return NET_EAGAIN;
    u64 start = ng_now_ms();
    while (!ready(k)) {
        if (timeout_ms && ng_now_ms() - start >= (u64)timeout_ms) return NET_ETIMEDOUT;
        net_wait();
    }
    return 0;
}

static int can_accept(sock_t *k) { return tcp_readable(k->tcp) || k->tcp->state != TCP_LISTEN; }
static int can_read(sock_t *k) { return k->tcp ? tcp_readable(k->tcp) : k->udp->q != NULL; }
static int can_write(sock_t *k) { return k->tcp ? tcp_writable(k->tcp) || k->tcp->state == TCP_CLOSED : 1; }
static int connect_done(sock_t *k) { return k->tcp->state != TCP_SYN_SENT; }

int sock_accept_sa(int s, net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k || !k->tcp || k->tcp->state != TCP_LISTEN) return NET_EINVAL;
    for (;;) {
        int r = wait_for(k, can_accept, k->rcv_timeout);
        if (r) return r;
        if (k->tcp->state != TCP_LISTEN) return NET_EINVAL;
        int n = new_slot();
        if (n < 0) return NET_ENOMEM;
        tcp_pcb *c = tcp_accept(k->tcp);
        if (!c) { socks[n].used = 0; continue; }
        socks[n].used = 1;
        socks[n].type = SOCK_STREAM;
        socks[n].af = k->af;
        socks[n].v6only = k->v6only;
        socks[n].owner = k->owner;
        socks[n].tcp = c;
        out_addr(k, &c->rip, c->rport, c->scope, a);
        return n;
    }
}

int sock_accept(int s, u32 *ip, u16 *port)
{
    net_sockaddr a;
    int n = sock_accept_sa(s, &a);
    if (n >= 0) { if (ip) *ip = ip6_v4(&a.addr); if (port) *port = a.port; }
    return n;
}

int sock_connect_sa(int s, const net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    ip6_addr ip;
    int r = in_addr(k, a, &ip);
    if (r) return r;
    set_fam(k);
    if (k->udp) return udp_connect6(k->udp, &ip, a->port, a->scope);
    if (k->connecting && k->tcp->state == TCP_SYN_SENT) return NET_EALREADY;
    if (k->tcp->state == TCP_CLOSED && k->tcp->err) {          /* a failed attempt: start fresh */
        tcp_pcb *t = tcp_new();
        if (!t) return NET_ENOMEM;
        t->fam = k->tcp->fam;
        if (k->tcp->lport) { t->lip = k->tcp->lip; }
        tcp_close(k->tcp);
        k->tcp = t;
    }
    r = tcp_connect6(k->tcp, &ip, a->port, a->scope);
    if (r) return r;
    k->connecting = 1;
    if (NONBLOCK(k)) return NET_EINPROGRESS;
    wait_for(k, connect_done, 0);                               /* SYN retries end it (about 2 min) */
    k->connecting = 0;
    if (k->tcp->state == TCP_CLOSED) return k->tcp->err ? k->tcp->err : NET_ECONNREFUSED;
    return 0;
}

int sock_connect(int s, u32 ip, u16 port) { net_sockaddr a = v4(ip, port); return sock_connect_sa(s, &a); }

int sock_send(int s, const void *buf, int len)
{
    sock_t *k = get(s);
    if (!k || len < 0) return NET_EINVAL;
    if (k->udp) return udp_sendto6(k->udp, buf, len, NULL, 0, 0);
    if (k->tcp->state == TCP_SYN_SENT && !NONBLOCK(k)) wait_for(k, connect_done, 0);
    int done = 0;
    while (done < len) {
        int r = tcp_write(k->tcp, (const u8 *)buf + done, len - done);
        if (r < 0) return done ? done : r;
        done += r;
        if (done == len) break;
        r = wait_for(k, can_write, k->snd_timeout);
        if (r) return done ? done : r;
    }
    return done;
}

int sock_recv(int s, void *buf, int len)
{
    sock_t *k = get(s);
    if (!k || len < 0) return NET_EINVAL;
    if (k->udp) return sock_recvfrom_sa(s, buf, len, NULL);
    int r = wait_for(k, can_read, k->rcv_timeout);
    if (r) return r;
    return tcp_read(k->tcp, buf, len);
}

int sock_sendto_sa(int s, const void *buf, int len, const net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp || !a) return sock_send(s, buf, len);
    ip6_addr ip;
    int r = in_addr(k, a, &ip);
    if (r) return r;
    set_fam(k);
    return udp_sendto6(k->udp, buf, len, &ip, a->port, a->scope);
}

int sock_sendto(int s, const void *buf, int len, u32 ip, u16 port)
{
    if (!ip) return sock_sendto_sa(s, buf, len, NULL);
    net_sockaddr a = v4(ip, port);
    return sock_sendto_sa(s, buf, len, &a);
}

int sock_recvfrom_sa(int s, void *buf, int len, net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) {
        out_addr(k, &k->tcp->rip, k->tcp->rport, k->tcp->scope, a);
        return sock_recv(s, buf, len);
    }
    set_fam(k);
    if (!k->udp->lport) { int r = udp_bind6(k->udp, NULL, 0); if (r) return r; }
    int r = wait_for(k, can_read, k->rcv_timeout);
    if (r) return r;
    ip6_addr src;
    u16 port;
    u32 scope;
    r = udp_recvfrom6(k->udp, buf, len, &src, &port, &scope);
    if (r >= 0) out_addr(k, &src, port, scope, a);
    return r;
}

int sock_recvfrom(int s, void *buf, int len, u32 *ip, u16 *port)
{
    net_sockaddr a;
    int n = sock_recvfrom_sa(s, buf, len, &a);
    if (n >= 0) { if (ip) *ip = ip6_v4(&a.addr); if (port) *port = a.port; }
    return n;
}

int sock_shutdown(int s, int how)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp && (how == 1 || how == 2)) return tcp_shutdown(k->tcp);
    return 0;
}

int sock_close(int s)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    NET_LOCK();
    k->used = -1;                                          /* nobody else gets it now */
    NET_UNLOCK();
    if (k->tcp) tcp_close(k->tcp);
    if (k->udp) udp_free(k->udp);
    k->used = 0;
    return 0;
}

void sock_close_owner(void *owner)
{
    for (int i = 0; i < SOCK_MAX; i++) if (socks[i].used == 1 && socks[i].owner == owner) sock_close(i);
}

int sock_set_nonblock(int s, int on)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    k->nonblock = on;
    return 0;
}

int sock_set_timeout(int s, int recv_ms, int send_ms)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (recv_ms >= 0) k->rcv_timeout = recv_ms;
    if (send_ms >= 0) k->snd_timeout = send_ms;
    return 0;
}

int sock_set_v6only(int s, int on)
{
    sock_t *k = get(s);
    if (!k || k->af != NET_AF_INET6) return NET_EINVAL;
    if ((k->tcp && (k->tcp->lport || k->tcp->state != TCP_CLOSED)) || (k->udp && k->udp->lport)) return NET_EINVAL;   /* before bind/connect only */
    k->v6only = on != 0;
    set_fam(k);
    return 0;
}

int sock_get_v6only(int s) { sock_t *k = get(s); return !k || k->af != NET_AF_INET6 ? NET_EINVAL : k->v6only; }
int sock_family(int s) { sock_t *k = get(s); return k ? k->af : NET_EINVAL; }

int sock_getname_sa(int s, int peer, net_sockaddr *a)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) {
        if (peer && k->tcp->state < TCP_SYN_SENT) return NET_ENOTCONN;
        if (peer) out_addr(k, &k->tcp->rip, k->tcp->rport, k->tcp->scope, a);
        else out_addr(k, &k->tcp->lip, k->tcp->lport, k->tcp->scope, a);
    } else {
        if (peer && !k->udp->rport) return NET_ENOTCONN;
        if (peer) out_addr(k, &k->udp->rip, k->udp->rport, k->udp->scope, a);
        else out_addr(k, &k->udp->lip, k->udp->lport, k->udp->scope, a);
    }
    return 0;
}

int sock_getname(int s, int peer, u32 *ip, u16 *port)
{
    net_sockaddr a;
    int r = sock_getname_sa(s, peer, &a);
    if (!r) { *ip = ip6_v4(&a.addr); *port = a.port; }
    return r;
}

int sock_nread(int s)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) return (int)k->tcp->rbuf_len;
    return k->udp->q ? k->udp->q->len : 0;
}

int sock_error(int s)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    return k->tcp ? k->tcp->err : k->udp->err;
}

/* 0 new, 1 listening, 2 connecting, 3 connected, 4 closed or failed */
int sock_state(int s)
{
    sock_t *k = get(s);
    if (!k) return 4;
    if (!k->tcp) return k->udp->rport ? 3 : 0;
    int st = k->tcp->state;
    return st == TCP_LISTEN ? 1 : st == TCP_SYN_SENT ? 2 : st == TCP_CLOSED ? (k->connecting || k->tcp->err || k->tcp->rport ? 4 : 0) : st < TCP_ESTABLISHED ? 2 : 3;
}
void sock_set_owner(int s, void *owner) { sock_t *k = get(s); if (k) k->owner = owner; }

int sock_type(int s) { sock_t *k = get(s); return k ? k->type : NET_EINVAL; }

static int ready_events(sock_t *k)
{
    int ev = 0;
    if (k->tcp && k->tcp->state == TCP_SYN_SENT) return 0;
    if (can_read(k)) ev |= SOCK_POLL_READ;
    if (k->tcp ? tcp_writable(k->tcp) : 1) ev |= SOCK_POLL_WRITE;
    if (k->tcp && k->connecting && k->tcp->state == TCP_CLOSED) ev |= SOCK_POLL_EXCEPT;
    if (k->tcp && k->tcp->state >= TCP_ESTABLISHED) k->connecting = 0;
    return ev;
}

int sock_poll(const int *sds, int *events, int n, int timeout_ms)
{
    int want[SOCK_MAX];
    if (n > SOCK_MAX) return NET_EINVAL;
    for (int i = 0; i < n; i++) want[i] = events[i];
    u64 start = ng_now_ms();
    for (;;) {
        int count = 0;
        net_poll();
        for (int i = 0; i < n; i++) {
            sock_t *k = get(sds[i]);
            if (!k) return NET_EINVAL;
            events[i] = ready_events(k) & want[i];
            if (events[i]) count++;
        }
        if (count || (timeout_ms >= 0 && ng_now_ms() - start >= (u64)timeout_ms)) return count;
        ng_wait();
    }
}

int sock_wsa_error(int err)
{
    switch (err) {
    case NET_EAGAIN:       return 10035;    /* WSAEWOULDBLOCK */
    case NET_EINPROGRESS:  return 10035;    /* Winsock reports a pending connect as WOULDBLOCK */
    case NET_EALREADY:     return 10037;
    case NET_EMSGSIZE:     return 10040;
    case NET_EAFNOSUPPORT: return 10047;
    case NET_EADDRINUSE:   return 10048;
    case NET_EADDRNOTAVAIL: return 10049;
    case NET_ENETUNREACH:  return 10051;
    case NET_ECONNRESET:   return 10054;
    case NET_ENOMEM:       return 10055;    /* WSAENOBUFS */
    case NET_EISCONN:      return 10056;
    case NET_ENOTCONN:     return 10057;
    case NET_ETIMEDOUT:    return 10060;
    case NET_ECONNREFUSED: return 10061;
    case NET_EHOSTUNREACH: return 10065;
    default:               return 10022;    /* WSAEINVAL */
    }
}
