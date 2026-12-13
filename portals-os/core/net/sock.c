/*
 * sock.c - the kernel socket API (see sock.h) on top of tcp.c and udp.c.
 */
#include "sock.h"

typedef struct {
    int used, type, nonblock, connecting;      /* used: 0 free, -1 being set up or closed, 1 open */
    int rcv_timeout, snd_timeout;           /* ms; 0 = forever */
    void *owner;
    tcp_pcb *tcp;
    udp_pcb *udp;
} sock_t;

static sock_t socks[SOCK_MAX];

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

int sock_socket(int type, void *owner)
{
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return NET_EINVAL;
    int s = new_slot();
    if (s < 0) return NET_ENOMEM;
    sock_t *k = &socks[s];
    if (type == SOCK_STREAM) k->tcp = tcp_new(); else k->udp = udp_new();
    if (!k->tcp && !k->udp) { k->used = 0; return NET_ENOMEM; }
    k->used = 1;
    k->type = type;
    k->owner = owner;
    return s;
}

int sock_bind(int s, u32 ip, u16 port)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    return k->tcp ? tcp_bind(k->tcp, ip, port) : udp_bind(k->udp, ip, port);
}

int sock_listen(int s, int backlog)
{
    sock_t *k = get(s);
    if (!k || !k->tcp) return NET_EINVAL;
    if (!k->tcp->lport) { int r = tcp_bind(k->tcp, 0, 0); if (r) return r; }
    return tcp_listen(k->tcp, backlog);
}

/* Wait until ready() or the timeout (0 = forever); NET_EAGAIN / NET_ETIMEDOUT otherwise. */
static int wait_for(sock_t *k, int (*ready)(sock_t *), int timeout_ms)
{
    if (ready(k)) return 0;
    if (k->nonblock) return NET_EAGAIN;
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

int sock_accept(int s, u32 *ip, u16 *port)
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
        socks[n].owner = k->owner;
        socks[n].tcp = c;
        if (ip) *ip = c->rip;
        if (port) *port = c->rport;
        return n;
    }
}

int sock_connect(int s, u32 ip, u16 port)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->udp) return udp_connect(k->udp, ip, port);
    if (k->connecting && k->tcp->state == TCP_SYN_SENT) return NET_EALREADY;
    if (k->tcp->state == TCP_CLOSED && k->tcp->err) {          /* a failed attempt: start fresh */
        tcp_pcb *t = tcp_new();
        if (!t) return NET_ENOMEM;
        tcp_close(k->tcp);
        k->tcp = t;
    }
    int r = tcp_connect(k->tcp, ip, port);
    if (r) return r;
    k->connecting = 1;
    if (k->nonblock) return NET_EINPROGRESS;
    wait_for(k, connect_done, 0);                               /* SYN retries end it (about 2 min) */
    k->connecting = 0;
    if (k->tcp->state == TCP_CLOSED) return k->tcp->err ? k->tcp->err : NET_ECONNREFUSED;
    return 0;
}

int sock_send(int s, const void *buf, int len)
{
    sock_t *k = get(s);
    if (!k || len < 0) return NET_EINVAL;
    if (k->udp) return udp_sendto(k->udp, buf, len, 0, 0);
    if (k->tcp->state == TCP_SYN_SENT && !k->nonblock) wait_for(k, connect_done, 0);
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
    if (k->udp) return sock_recvfrom(s, buf, len, NULL, NULL);
    int r = wait_for(k, can_read, k->rcv_timeout);
    if (r) return r;
    return tcp_read(k->tcp, buf, len);
}

int sock_sendto(int s, const void *buf, int len, u32 ip, u16 port)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) return sock_send(s, buf, len);
    return udp_sendto(k->udp, buf, len, ip, port);
}

int sock_recvfrom(int s, void *buf, int len, u32 *ip, u16 *port)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) {
        if (ip) *ip = k->tcp->rip;
        if (port) *port = k->tcp->rport;
        return sock_recv(s, buf, len);
    }
    if (!k->udp->lport) { int r = udp_bind(k->udp, 0, 0); if (r) return r; }
    int r = wait_for(k, can_read, k->rcv_timeout);
    if (r) return r;
    return udp_recvfrom(k->udp, buf, len, ip, port);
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

int sock_getname(int s, int peer, u32 *ip, u16 *port)
{
    sock_t *k = get(s);
    if (!k) return NET_EINVAL;
    if (k->tcp) {
        if (peer && k->tcp->state < TCP_SYN_SENT) return NET_ENOTCONN;
        *ip = peer ? k->tcp->rip : k->tcp->lip;
        *port = peer ? k->tcp->rport : k->tcp->lport;
    } else {
        if (peer && !k->udp->rport) return NET_ENOTCONN;
        *ip = peer ? k->udp->rip : k->udp->lip;
        *port = peer ? k->udp->rport : k->udp->lport;
    }
    return 0;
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
    case NET_EADDRINUSE:   return 10048;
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
