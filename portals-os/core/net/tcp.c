/*
 * tcp.c - TCP (RFC 9293), kept small:
 *   - three-way handshake both ways, FIN/RST, TIME_WAIT (2 s, "short");
 *   - sliding window with 64 KB buffers each way, MSS option, window
 *     scaling (RFC 7323: we accept the peer's scale; ours is 0, as our
 *     window never exceeds 64 KB);
 *   - retransmission timer per RFC 6298 (Karn's rule, exponential backoff),
 *     go-back-N on timeout, fast retransmit on 3 duplicate ACKs, Reno-style
 *     congestion window (slow start, congestion avoidance);
 *   - out-of-order segments are kept (up to 32) and merged when the hole fills;
 *   - every data segment is ACKed at once (no delayed ACKs), no Nagle.
 *   - IPv4 and IPv6 (addresses as ip6_addr, IPv4 ones v4-mapped): MSS
 *     from the route's MTU (- 40 / - 60), over IPv6 segments also keep to
 *     the path MTU; "packet too big" resends at once with the new size,
 *     "unreachable" while connecting fails the connect (RFC 5461 hard
 *     errors: port unreachable, no route, administratively prohibited).
 * Not yet: SACK, timestamps, keep-alive, urgent data, persist backoff.
 */
#include "net.h"

#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

#define RTO_INIT   1000
#define RTO_MIN    200
#define RTO_MAX    60000
#define SYN_TRIES  6
#define DATA_TRIES 10
#define TIME_WAIT_MS 2000
#define FIN_WAIT_2_MS 30000
#define OOO_MAX    32

tcp_pcb *tcp_pcbs;
const char *tcp_state_names[] = { "CLOSED", "LISTEN", "SYN_SENT", "SYN_RCVD", "ESTABLISHED", "FIN_WAIT_1",
                                  "FIN_WAIT_2", "CLOSE_WAIT", "CLOSING", "LAST_ACK", "TIME_WAIT" };
static u16 tcp_next_port = 49152;

static u32 min32(u32 a, u32 b) { return a < b ? a : b; }
static u32 rcv_window(tcp_pcb *t) { return min32(t->rbuf_size - t->rbuf_len, 65535); }
static u16 local_mss(const ip6_addr *rip, u32 scope)
{
    if (!ip6_is_v4(rip)) return (u16)(ip6_path_mtu(rip, scope) - 60);
    u32 hop;
    netif *n = ip_route(ip6_v4(rip), 0, &hop);
    return (u16)((n ? n->mtu : 576) - 40);
}

/* The largest segment we send now: the peer's MSS, over IPv6 also the path MTU. */
static u32 seg_mss(tcp_pcb *t)
{
    if (ip6_is_v4(&t->rip)) return t->mss;
    u32 m = ip6_path_mtu(&t->rip, t->scope) - 60;
    return m < t->mss ? m : t->mss;
}

/* ---- sending ----------------------------------------------------------- */
/* Prepend a TCP header to the payload in nb and send it. */
static int xmit(const ip6_addr *lip, const ip6_addr *rip, u32 scope, u16 lport, u16 rport, u32 seq, u32 ack,
                u8 flags, u16 wnd, const u8 *opt, int optlen, nbuf *nb)
{
    u8 *h = nb_push(nb, 20 + optlen);
    put16(h, lport); put16(h + 2, rport);
    put32(h + 4, seq); put32(h + 8, ack);
    h[12] = (u8)((20 + optlen) / 4) << 4; h[13] = flags;
    put16(h + 14, wnd); put16(h + 16, 0); put16(h + 18, 0);
    if (optlen) memcpy(h + 20, opt, (size_t)optlen);
    if (ip6_is_v4(rip)) {
        put16(h + 16, csum_fold(csum_add(csum_pseudo(ip6_v4(lip), ip6_v4(rip), IP_TCP, (u16)nb->len), h, (size_t)nb->len)));
        return ip_output(nb, ip6_v4(lip), ip6_v4(rip), IP_TCP);
    }
    put16(h + 16, csum_fold(csum_add(csum_pseudo6(lip, rip, (u32)nb->len, IP_TCP), h, (size_t)nb->len)));
    return ip6_output(nb, lip, rip, IP_TCP, scope);
}

/* One segment of this connection: n bytes of the send buffer from offset off. */
static void send_seg(tcp_pcb *t, u32 seq, u8 flags, u32 off, u32 n)
{
    nbuf nb;
    nb_init(&nb);
    u8 *d = nb_data(&nb);
    for (u32 i = 0; i < n; ) {                           /* the send buffer is a ring */
        u32 pos = (t->sbuf_head + off + i) % t->sbuf_size;
        u32 chunk = min32(n - i, t->sbuf_size - pos);
        memcpy(d + i, t->sbuf + pos, chunk);
        i += chunk;
    }
    nb.len = (int)n;
    u8 opt[8];
    int optlen = 0;
    if (flags & F_SYN) {                                  /* MSS, and window scale 0 */
        opt[0] = 2; opt[1] = 4; put16(opt + 2, local_mss(&t->rip, t->scope));
        optlen = 4;
        if (t->state == TCP_SYN_SENT || t->ws_ok) { opt[4] = 1; opt[5] = 3; opt[6] = 3; opt[7] = 0; optlen = 8; }
    }
    u32 wnd = rcv_window(t);
    if (flags & F_ACK) t->rcv_adv = t->rcv_nxt + wnd;
    xmit(&t->lip, &t->rip, t->scope, t->lport, t->rport, seq, (flags & F_ACK) ? t->rcv_nxt : 0, flags, (u16)wnd, opt, optlen, &nb);
}

/* A pure ACK carries snd_max: after a timeout snd_nxt goes back, but the
 * peer has seen up to snd_max and would find a smaller number "old". */
static void send_ack(tcp_pcb *t) { send_seg(t, t->snd_max, F_ACK, 0, 0); }

static void send_syn(tcp_pcb *t)
{
    send_seg(t, t->iss, t->state == TCP_SYN_RCVD ? F_SYN | F_ACK : F_SYN, 0, 0);
}

/* Reply to a segment that belongs to no connection (RFC 9293 3.10.7.1). */
static void send_reset(const ip6_addr *lip, const ip6_addr *rip, u32 scope, u16 lport, u16 rport, u8 flags, u32 seq, u32 ack, int seglen)
{
    nbuf nb;
    nb_init(&nb);
    if (flags & F_ACK) xmit(lip, rip, scope, lport, rport, ack, 0, F_RST, 0, NULL, 0, &nb);
    else xmit(lip, rip, scope, lport, rport, 0, seq + (u32)seglen, F_RST | F_ACK, 0, NULL, 0, &nb);
}

/* Send what the windows allow from the send buffer, then the FIN. */
static void tcp_output(tcp_pcb *t)
{
    if (t->state < TCP_ESTABLISHED || t->state == TCP_FIN_WAIT_2 || t->state == TCP_TIME_WAIT) return;
    u32 wnd = min32(t->snd_wnd, t->cwnd), mss = seg_mss(t);
    u64 now = ng_now_ms();
    for (;;) {
        u32 off = t->snd_nxt - t->snd_una;
        if (off > t->sbuf_len) break;                     /* only the FIN is outstanding */
        u32 avail = t->sbuf_len - off;
        int want_fin = t->fin_queued && !t->fin_sent;
        if (!avail && !want_fin) break;
        u32 room = wnd > off ? wnd - off : 0;
        u32 n = min32(min32(avail, mss), room);
        if (avail && !n) {                                /* window full */
            if (!t->rtx_at) t->rtx_at = now + t->rto;     /* zero window: probe later */
            break;
        }
        int fin = want_fin && off + n == t->sbuf_len;
        send_seg(t, t->snd_nxt, F_ACK | (n ? F_PSH : 0) | (fin ? F_FIN : 0), off, n);
        if (!t->timing && n && SEQ_GEQ(t->snd_nxt, t->snd_max)) {   /* time new data only (Karn) */
            t->timing = 1; t->rtt_seq = t->snd_nxt; t->rtt_start = now;
        }
        t->snd_nxt += n + (u32)fin;
        if (fin) t->fin_sent = 1;
        if (SEQ_GT(t->snd_nxt, t->snd_max)) t->snd_max = t->snd_nxt;
        if (!t->rtx_at) t->rtx_at = now + t->rto;
        if (!n) break;
    }
}

/* ---- connection setup and teardown ------------------------------------- */
static tcp_pcb *pcb_alloc(void)
{
    tcp_pcb *t = kmalloc(sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->sbuf_size = t->rbuf_size = TCP_BUF_SIZE;
    t->sbuf = kmalloc(TCP_BUF_SIZE);
    t->rbuf = kmalloc(TCP_BUF_SIZE);
    if (!t->sbuf || !t->rbuf) { kfree(t->sbuf); kfree(t->rbuf); kfree(t); return NULL; }
    t->rto = RTO_INIT;
    t->mss = 536;
    t->fam = NET_FAM_V4;
    t->ssthresh = 0x7FFFFFFF;
    t->next = tcp_pcbs;
    tcp_pcbs = t;
    return t;
}

static void pcb_free(tcp_pcb *t)
{
    for (tcp_pcb **pp = &tcp_pcbs; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
    while (t->ooo) { tcp_seg *s = t->ooo; t->ooo = s->next; kfree(s); }
    kfree(t->sbuf); kfree(t->rbuf); kfree(t);
}

static void set_closed(tcp_pcb *t, int err)
{
    t->state = TCP_CLOSED;
    if (err && !t->err) t->err = err;
    t->rtx_at = t->tw_at = 0;
}

/* Free connections nobody needs any more: closed ones the program let go,
 * and closed ones still waiting in a listener's accept queue. */
static void reap(void)
{
    for (tcp_pcb *t = tcp_pcbs, *nx; t; t = nx) {
        nx = t->next;
        if (t->state != TCP_CLOSED || (!t->app_closed && !t->parent)) continue;
        if (t->parent) {
            for (tcp_pcb **pp = &t->parent->acceptq; *pp; pp = &(*pp)->qnext)
                if (*pp == t) { *pp = t->qnext; break; }
            t->parent->pending--;
        }
        pcb_free(t);
        nx = tcp_pcbs;                                    /* the list changed: start over */
    }
}

static void start_conn(tcp_pcb *t)
{
    t->iss = ng_random();
    t->snd_una = t->iss;
    t->snd_nxt = t->snd_max = t->iss + 1;
    t->rtx_at = ng_now_ms() + t->rto;
}

static void parse_options(tcp_pcb *t, const u8 *h, int hl)
{
    t->mss = 536;                                         /* RFC 9293 default */
    for (int i = 20; i < hl; ) {
        u8 kind = h[i];
        if (kind == 0) break;
        if (kind == 1) { i++; continue; }
        if (i + 1 >= hl || h[i + 1] < 2 || i + h[i + 1] > hl) break;
        if (kind == 2 && h[i + 1] == 4) t->mss = get16(h + i + 2);
        if (kind == 3 && h[i + 1] == 3) { t->ws_ok = 1; t->snd_scale = h[i + 2] > 14 ? 14 : h[i + 2]; }
        i += h[i + 1];
    }
    u16 mine = local_mss(&t->rip, t->scope);
    if (t->mss > mine) t->mss = mine;
    if (t->mss < 64) t->mss = 64;
    t->cwnd = 10u * t->mss;                               /* RFC 6928 initial window */
}

/* ---- the program's side ------------------------------------------------ */
static int port_in_use(u16 port, const ip6_addr *ip, u8 fam)
{
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next)
        if (t->lport == port && t->state != TCP_CLOSED && t->state != TCP_TIME_WAIT && (t->fam & fam) &&
            (ip6_unspec(&t->lip) || !ip || ip6_unspec(ip) || ip6_eq(&t->lip, ip))) return 1;
    return 0;
}

tcp_pcb *tcp_new(void)
{
    NET_LOCK();
    tcp_pcb *t = pcb_alloc();
    NET_UNLOCK();
    return t;
}

int tcp_bind6(tcp_pcb *t, const ip6_addr *ip, u16 port)
{
    int r = 0;
    u8 fam = t->fam;
    if (ip && !ip6_unspec(ip)) {
        fam &= ip6_is_v4(ip) ? NET_FAM_V4 : NET_FAM_V6;
        if (!fam) return NET_EINVAL;
        if (!ip6_is_v4(ip) && !ip6_addr_if(ip)) return NET_EADDRNOTAVAIL;
    }
    NET_LOCK();
    if (!port) {
        for (int i = 0; i < 16384 && !port; i++) {
            u16 p = tcp_next_port++;
            if (tcp_next_port < 49152) tcp_next_port = 49152;
            if (!port_in_use(p, ip, fam)) port = p;
        }
        if (!port) r = NET_EADDRINUSE;
    } else if (port_in_use(port, ip, fam)) r = NET_EADDRINUSE;
    if (!r) { t->lip = ip ? *ip : ip6_any; t->lport = port; t->fam = fam; }
    NET_UNLOCK();
    return r;
}

int tcp_bind(tcp_pcb *t, u32 ip, u16 port)
{
    ip6_addr a = ip6_from_v4(ip);
    return tcp_bind6(t, ip ? &a : NULL, port);
}

int tcp_listen(tcp_pcb *t, int backlog)
{
    if (!t->lport || t->state != TCP_CLOSED) return NET_EINVAL;
    t->backlog = backlog < 1 ? 1 : backlog > 64 ? 64 : backlog;
    t->state = TCP_LISTEN;
    return 0;
}

tcp_pcb *tcp_accept(tcp_pcb *l)
{
    NET_LOCK();
    tcp_pcb *c = NULL;
    for (tcp_pcb **pp = &l->acceptq; *pp; pp = &(*pp)->qnext)
        if ((*pp)->state >= TCP_ESTABLISHED) {
            c = *pp;
            *pp = c->qnext;
            c->parent = NULL;
            c->qnext = NULL;
            l->pending--;
            break;
        }
    NET_UNLOCK();
    return c;
}

int tcp_connect6(tcp_pcb *t, const ip6_addr *ip, u16 port, u32 scope)
{
    if (t->state == TCP_ESTABLISHED) return NET_EISCONN;
    if (t->state != TCP_CLOSED) return NET_EALREADY;
    int v4 = ip6_is_v4(ip);
    if (!ip6_unspec(&t->lip) && ip6_is_v4(&t->lip) != v4) return NET_EINVAL;
    if (!t->lport) { int r = tcp_bind6(t, &t->lip, 0); if (r) return r; }
    NET_LOCK();
    if (v4) {
        u32 hop;
        u32 lip = ip6_unspec(&t->lip) ? 0 : ip6_v4(&t->lip);
        if (!ip_route(ip6_v4(ip), lip, &hop)) { NET_UNLOCK(); return NET_ENETUNREACH; }
        if (!lip) t->lip = ip6_from_v4(ip_src_for(ip6_v4(ip)));
    } else {
        ip6_addr hop;
        if (!ip6_route(ip, ip6_unspec(&t->lip) ? NULL : &t->lip, scope, &hop)) { NET_UNLOCK(); return NET_ENETUNREACH; }
        if (ip6_unspec(&t->lip) && ip6_src_for(ip, scope, &t->lip)) { NET_UNLOCK(); return NET_ENETUNREACH; }
    }
    t->rip = *ip; t->rport = port; t->scope = scope;
    t->err = 0;
    t->state = TCP_SYN_SENT;
    t->mss = local_mss(ip, scope);
    start_conn(t);
    send_syn(t);
    NET_UNLOCK();
    return 0;
}

int tcp_connect(tcp_pcb *t, u32 ip, u16 port)
{
    ip6_addr a = ip6_from_v4(ip);
    return tcp_connect6(t, &a, port, 0);
}

int tcp_write(tcp_pcb *t, const void *data, int len)
{
    NET_LOCK();
    int r;
    if (t->err) r = t->err;
    else if (t->fin_queued || t->state == TCP_CLOSED || t->state == TCP_LISTEN) r = NET_ENOTCONN;
    else {
        u32 n = min32((u32)len, t->sbuf_size - t->sbuf_len);
        for (u32 i = 0; i < n; ) {
            u32 pos = (t->sbuf_head + t->sbuf_len) % t->sbuf_size;
            u32 chunk = min32(n - i, t->sbuf_size - pos);
            memcpy(t->sbuf + pos, (const u8 *)data + i, chunk);
            t->sbuf_len += chunk;
            i += chunk;
        }
        tcp_output(t);
        r = (int)n;
    }
    NET_UNLOCK();
    return r;
}

int tcp_read(tcp_pcb *t, void *buf, int len)
{
    int peek = (len & NET_PEEK) != 0;
    len &= ~NET_PEEK;
    NET_LOCK();
    int r;
    if (t->rbuf_len) {
        u32 n = min32((u32)len, t->rbuf_len), head = t->rbuf_head;
        for (u32 i = 0; i < n; ) {
            u32 chunk = min32(n - i, t->rbuf_size - head);
            memcpy((u8 *)buf + i, t->rbuf + head, chunk);
            head = (head + chunk) % t->rbuf_size;
            i += chunk;
        }
        if (!peek) { t->rbuf_head = head; t->rbuf_len -= n; }
        r = (int)n;
        /* The window opened enough to tell the peer (avoids a stall when it was full). */
        if (!peek && t->state >= TCP_ESTABLISHED && !t->fin_rcvd &&
            (t->rcv_nxt + rcv_window(t)) - t->rcv_adv >= 2u * t->mss)
            send_ack(t);
    } else if (t->fin_rcvd) r = 0;
    else if (t->err) r = t->err;
    else if (t->state == TCP_CLOSED) r = NET_ENOTCONN;
    else r = NET_EAGAIN;
    NET_UNLOCK();
    return r;
}

int tcp_shutdown(tcp_pcb *t)
{
    NET_LOCK();
    if (t->state == TCP_ESTABLISHED || t->state == TCP_SYN_RCVD) t->state = TCP_FIN_WAIT_1;
    else if (t->state == TCP_CLOSE_WAIT) t->state = TCP_LAST_ACK;
    else if (t->state == TCP_SYN_SENT || t->state == TCP_LISTEN) set_closed(t, 0);
    else { NET_UNLOCK(); return 0; }
    t->fin_queued = 1;
    tcp_output(t);
    NET_UNLOCK();
    return 0;
}

void tcp_abort(tcp_pcb *t)
{
    NET_LOCK();
    if (t->state >= TCP_SYN_RCVD && t->state != TCP_TIME_WAIT) {
        nbuf nb;
        nb_init(&nb);
        xmit(&t->lip, &t->rip, t->scope, t->lport, t->rport, t->snd_nxt, 0, F_RST, 0, NULL, 0, &nb);
    }
    set_closed(t, NET_ECONNRESET);
    t->app_closed = 1;
    reap();
    NET_UNLOCK();
}

void tcp_close(tcp_pcb *t)
{
    NET_LOCK();
    if (t->state == TCP_LISTEN)                            /* drop connections nobody accepted */
        while (t->acceptq) {
            tcp_pcb *c = t->acceptq;
            t->acceptq = c->qnext;
            c->parent = NULL;
            tcp_abort(c);
        }
    if (t->rbuf_len && t->state != TCP_CLOSED) { NET_UNLOCK(); tcp_abort(t); return; }  /* unread data: RST */
    t->app_closed = 1;
    tcp_shutdown(t);
    if (t->state == TCP_FIN_WAIT_2) t->tw_at = ng_now_ms() + FIN_WAIT_2_MS;
    reap();
    NET_UNLOCK();
}

int tcp_readable(tcp_pcb *t)
{
    if (t->state == TCP_LISTEN) {
        for (tcp_pcb *c = t->acceptq; c; c = c->qnext) if (c->state >= TCP_ESTABLISHED) return 1;
        return 0;
    }
    return t->rbuf_len || t->fin_rcvd || t->err || t->state == TCP_CLOSED;
}

int tcp_writable(tcp_pcb *t)
{
    if (t->err) return 1;
    return (t->state == TCP_ESTABLISHED || t->state == TCP_CLOSE_WAIT) && t->sbuf_len < t->sbuf_size;
}

/* ---- receiving --------------------------------------------------------- */
static void append(tcp_pcb *t, const u8 *d, u32 n)
{
    for (u32 i = 0; i < n; ) {
        u32 pos = (t->rbuf_head + t->rbuf_len) % t->rbuf_size;
        u32 chunk = min32(n - i, t->rbuf_size - pos);
        memcpy(t->rbuf + pos, d + i, chunk);
        t->rbuf_len += chunk;
        i += chunk;
    }
    t->rcv_nxt += n;
}

static void got_fin(tcp_pcb *t)
{
    if (t->fin_rcvd) return;
    t->fin_rcvd = 1;
    t->rcv_nxt++;
    if (t->state == TCP_ESTABLISHED || t->state == TCP_SYN_RCVD) t->state = TCP_CLOSE_WAIT;
    else if (t->state == TCP_FIN_WAIT_1) t->state = TCP_CLOSING;
    else if (t->state == TCP_FIN_WAIT_2) { t->state = TCP_TIME_WAIT; t->tw_at = ng_now_ms() + TIME_WAIT_MS; }
}

/* Keep a segment that arrived ahead of a hole (sorted by sequence number). */
static void ooo_store(tcp_pcb *t, u32 seq, const u8 *d, u32 n, int fin)
{
    tcp_seg **pp = &t->ooo;
    while (*pp && SEQ_LT((*pp)->seq, seq)) pp = &(*pp)->next;
    if (*pp && (*pp)->seq == seq && (u32)(*pp)->len >= n) return;   /* duplicate */
    if (t->ooo_count >= OOO_MAX) return;
    tcp_seg *s = kmalloc(sizeof *s + n);
    if (!s) return;
    s->seq = seq; s->len = (int)n; s->fin = fin;
    memcpy(s->data, d, n);
    s->next = *pp;
    *pp = s;
    t->ooo_count++;
}

/* In-order data (and FIN) at rcv_nxt; then whatever the queue can now add. */
static void take_data(tcp_pcb *t, u32 seq, const u8 *d, u32 n, int fin)
{
    if (SEQ_LT(seq, t->rcv_nxt)) {                        /* trim what we already have */
        u32 skip = t->rcv_nxt - seq;
        if (skip > n) return;                             /* all old, its FIN too */
        d += skip; n -= skip; seq = t->rcv_nxt;
    }
    if (seq != t->rcv_nxt) {
        if (SEQ_LT(seq, t->rcv_nxt + rcv_window(t))) ooo_store(t, seq, d, n, fin);
        return;
    }
    u32 room = t->rbuf_size - t->rbuf_len;
    if (n > room) { n = room; fin = 0; }                  /* beyond our window: dropped */
    append(t, d, n);
    if (fin) got_fin(t);
    while (t->ooo && !t->fin_rcvd && SEQ_LEQ(t->ooo->seq, t->rcv_nxt)) {
        tcp_seg *s = t->ooo;
        t->ooo = s->next;
        t->ooo_count--;
        u32 end = s->seq + (u32)s->len;
        if (SEQ_GT(end, t->rcv_nxt) || (s->fin && end == t->rcv_nxt)) {
            u32 skip = t->rcv_nxt - s->seq, m = (u32)s->len - skip;
            int f = s->fin;
            room = t->rbuf_size - t->rbuf_len;
            if (m > room) { m = room; f = 0; }
            append(t, s->data + skip, m);
            if (f) got_fin(t);
        }
        kfree(s);
    }
}

static void rtt_sample(tcp_pcb *t, u32 m)
{
    if (!t->srtt) { t->srtt = m << 3; t->rttvar = m << 1; }
    else {
        int delta = (int)m - (int)(t->srtt >> 3);
        t->srtt = (u32)((int)t->srtt + delta);
        if (delta < 0) delta = -delta;
        t->rttvar = (u32)((int)t->rttvar + delta - (int)(t->rttvar >> 2));
    }
    u32 rto = (t->srtt >> 3) + (t->rttvar > 10 ? t->rttvar : 10);
    t->rto = rto < RTO_MIN ? RTO_MIN : rto > RTO_MAX ? RTO_MAX : rto;
}

/* The ACK field of a segment in a synchronized state. */
static void process_ack(tcp_pcb *t, u32 seq, u32 ack, u32 win, u32 dlen)
{
    u64 now = ng_now_ms();
    if (SEQ_GT(ack, t->snd_max)) { send_ack(t); return; }        /* acks what we never sent */
    if (SEQ_GT(ack, t->snd_una)) {
        u32 acked = ack - t->snd_una, data = min32(acked, t->sbuf_len);
        t->sbuf_head = (t->sbuf_head + data) % t->sbuf_size;
        t->sbuf_len -= data;
        t->snd_una = ack;
        if (SEQ_LT(t->snd_nxt, t->snd_una)) t->snd_nxt = t->snd_una;
        if (t->timing && SEQ_GT(ack, t->rtt_seq)) { t->timing = 0; rtt_sample(t, (u32)(now - t->rtt_start)); }
        t->retries = 0;
        if (!ip6_is_v4(&t->rip)) nd6_confirm(&t->rip, t->scope);   /* forward progress: the neighbour is reachable */
        if (t->dupacks >= 3) t->cwnd = t->ssthresh;              /* leave fast recovery */
        else if (t->cwnd < t->ssthresh) t->cwnd += t->mss;       /* slow start */
        else t->cwnd += (u32)t->mss * t->mss / t->cwnd + 1;      /* congestion avoidance */
        t->dupacks = 0;
        t->rtx_at = t->snd_una == t->snd_max ? 0 : now + t->rto;
        if (t->fin_sent && t->snd_una == t->snd_max && !t->sbuf_len) {   /* our FIN is acknowledged */
            if (t->state == TCP_FIN_WAIT_1) {
                t->state = TCP_FIN_WAIT_2;
                if (t->app_closed) t->tw_at = now + FIN_WAIT_2_MS;
            } else if (t->state == TCP_CLOSING) { t->state = TCP_TIME_WAIT; t->tw_at = now + TIME_WAIT_MS; }
            else if (t->state == TCP_LAST_ACK) set_closed(t, 0);
        }
    } else if (ack == t->snd_una && !win) {
        t->retries = 0;                                           /* zero window: the peer is alive, keep probing */
    } else if (ack == t->snd_una && !dlen && t->snd_una != t->snd_max && (win << t->snd_scale) == t->snd_wnd) {
        if (++t->dupacks == 3) {                                  /* fast retransmit */
            u32 flight = t->snd_max - t->snd_una;
            t->ssthresh = flight / 2 > 2u * t->mss ? flight / 2 : 2u * t->mss;
            t->cwnd = t->ssthresh + 3u * t->mss;
            u32 n = min32(seg_mss(t), t->sbuf_len);
            if (n) send_seg(t, t->snd_una, F_ACK, 0, n);
            t->timing = 0;
        } else if (t->dupacks > 3) t->cwnd += t->mss;
    }
    if (SEQ_LT(t->snd_wl1, seq) || (t->snd_wl1 == seq && SEQ_LEQ(t->snd_wl2, ack))) {
        t->snd_wnd = win << t->snd_scale;
        t->snd_wl1 = seq; t->snd_wl2 = ack;
    }
}

static tcp_pcb *find_pcb(const ip6_addr *src, const ip6_addr *dst, u16 sport, u16 dport)
{
    tcp_pcb *listener = NULL;
    u8 fam = ip6_is_v4(src) ? NET_FAM_V4 : NET_FAM_V6;
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next) {
        if (t->lport != dport || t->state == TCP_CLOSED) continue;
        if (t->state == TCP_LISTEN) {
            if ((t->fam & fam) && (ip6_unspec(&t->lip) || ip6_eq(&t->lip, dst)) &&
                (!listener || ip6_unspec(&listener->lip))) listener = t;      /* a specific address wins */
            continue;
        }
        if (t->rport == sport && ip6_eq(&t->rip, src) && ip6_eq(&t->lip, dst)) return t;
    }
    return listener;
}

static void listen_input(tcp_pcb *l, const ip6_addr *src, const ip6_addr *dst, u32 scope, const u8 *h, int hl, u32 seq)
{
    if (l->pending >= l->backlog) return;                 /* full: the peer will retry */
    tcp_pcb *c = pcb_alloc();
    if (!c) return;
    c->lip = *dst; c->rip = *src; c->scope = scope; c->lport = l->lport; c->rport = get16(h);
    c->fam = ip6_is_v4(src) ? NET_FAM_V4 : NET_FAM_V6;
    c->irs = seq; c->rcv_nxt = seq + 1;
    parse_options(c, h, hl);
    c->snd_wnd = get16(h + 14);                           /* never scaled in a SYN */
    c->snd_wl1 = seq;
    c->state = TCP_SYN_RCVD;
    c->parent = l;
    tcp_pcb **pp = &l->acceptq;
    while (*pp) pp = &(*pp)->qnext;
    *pp = c;
    l->pending++;
    start_conn(c);
    send_syn(c);
}

static void segment(const ip6_addr *src, const ip6_addr *dst, u32 scope, const u8 *h, int len);

void tcp_input(netif *nif, u32 src, u32 dst, const u8 *h, int len)
{
    if (len < 20 || csum_fold(csum_add(csum_pseudo(src, dst, IP_TCP, (u16)len), h, (size_t)len)) != 0) {
        nif->rx_dropped++;
        return;
    }
    ip6_addr s = ip6_from_v4(src), d = ip6_from_v4(dst);
    segment(&s, &d, 0, h, len);
}

void tcp_input6(netif *nif, const ip6_addr *src, const ip6_addr *dst, const u8 *h, int len)
{
    if (len < 20 || ip6_is_mcast(dst) ||
        csum_fold(csum_add(csum_pseudo6(src, dst, (u32)len, IP_TCP), h, (size_t)len)) != 0) {
        nif->rx_dropped++;
        return;
    }
    segment(src, dst, ip6_is_ll(src) || ip6_is_ll(dst) ? (u32)nif->ifindex : 0, h, len);
}

/* An ICMPv6 error about a segment we sent (rip: its destination). */
void tcp_icmp6(const ip6_addr *rip, u16 lport, u16 rport, int type, int code)
{
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next) {
        if (t->lport != lport || t->rport != rport || !ip6_eq(&t->rip, rip) || t->state == TCP_LISTEN) continue;
        if (type == 2) {                                  /* packet too big: resend now, smaller */
            if (t->snd_una != t->snd_max && t->state >= TCP_ESTABLISHED) {
                t->snd_nxt = t->snd_una;
                t->fin_sent = 0;
                t->timing = 0;
                tcp_output(t);
            }
        } else if (type == 1 && t->state == TCP_SYN_SENT && (code == 0 || code == 1 || code == 4)) {
            set_closed(t, code == 4 ? NET_ECONNREFUSED : NET_EHOSTUNREACH);
        }
        return;
    }
}

static void segment(const ip6_addr *src, const ip6_addr *dst, u32 scope, const u8 *h, int len)
{
    int hl = (h[12] >> 4) * 4;
    if (hl < 20 || hl > len) return;
    u16 sport = get16(h), dport = get16(h + 2);
    u32 seq = get32(h + 4), ack = get32(h + 8), win = get16(h + 14);
    u8 fl = h[13];
    const u8 *d = h + hl;
    u32 dlen = (u32)(len - hl);
    int seglen = (int)dlen + !!(fl & F_SYN) + !!(fl & F_FIN);

    tcp_pcb *t = find_pcb(src, dst, sport, dport);
    if (!t) {
        if (!(fl & F_RST) && fw_closed_port(IP_TCP, src, sport, dport)) send_reset(dst, src, scope, dport, sport, fl, seq, ack, seglen);
        return;
    }

    if (t->state == TCP_LISTEN) {
        if (fl & F_RST) return;
        if (!fw_tcp_syn(src, sport, dport, t->app)) return;   /* the firewall: dropped (and logged) */
        if (fl & F_ACK) { send_reset(dst, src, scope, dport, sport, fl, seq, ack, seglen); return; }
        if (fl & F_SYN) listen_input(t, src, dst, scope, h, hl, seq);
        return;
    }

    if (t->state == TCP_SYN_SENT) {
        if ((fl & F_ACK) && ack != t->iss + 1) {
            if (!(fl & F_RST)) send_reset(dst, src, scope, dport, sport, fl, seq, ack, seglen);
            return;
        }
        if (fl & F_RST) { if (fl & F_ACK) set_closed(t, NET_ECONNREFUSED); return; }
        if (!(fl & F_SYN)) return;
        t->irs = seq;
        t->rcv_nxt = seq + 1;
        parse_options(t, h, hl);
        if (!(fl & F_ACK)) { t->state = TCP_SYN_RCVD; send_syn(t); return; }   /* simultaneous open */
        t->snd_una = ack;
        t->snd_wnd = win;
        t->snd_wl1 = seq; t->snd_wl2 = ack;
        if (!t->ws_ok) t->snd_scale = 0;
        t->state = TCP_ESTABLISHED;
        t->retries = 0;
        t->rtx_at = 0;
        send_ack(t);
        tcp_output(t);
        return;
    }

    /* Synchronized states. 1: is the segment in our receive window? */
    u32 rwnd = rcv_window(t);
    int ok;
    if (!seglen) ok = rwnd ? SEQ_GEQ(seq, t->rcv_nxt) && SEQ_LT(seq, t->rcv_nxt + rwnd) : seq == t->rcv_nxt;
    else ok = rwnd && ((SEQ_GEQ(seq, t->rcv_nxt) && SEQ_LT(seq, t->rcv_nxt + rwnd)) ||
                       (SEQ_GEQ(seq + (u32)seglen - 1, t->rcv_nxt) && SEQ_LT(seq + (u32)seglen - 1, t->rcv_nxt + rwnd)));
    if (!ok && seglen && seq == t->rcv_nxt) ok = 1;      /* zero window: still take ACKs */
    if (!ok) { if (!(fl & F_RST)) send_ack(t); goto out; }
    /* 2: reset (exact sequence number, else a "challenge ACK", RFC 5961) */
    if (fl & F_RST) {
        if (seq != t->rcv_nxt) send_ack(t);
        else set_closed(t, t->state == TCP_SYN_RCVD && t->parent ? 0 : NET_ECONNRESET);
        goto out;
    }
    /* 3: a SYN inside the window */
    if (fl & F_SYN) { send_ack(t); goto out; }
    /* 4: the ACK */
    if (!(fl & F_ACK)) goto out;
    if (t->state == TCP_SYN_RCVD) {
        if (ack != t->iss + 1) { send_reset(dst, src, scope, dport, sport, fl, seq, ack, seglen); goto out; }
        if (!t->ws_ok) t->snd_scale = 0;
        t->snd_una = ack;
        t->snd_wnd = win << t->snd_scale;
        t->snd_wl1 = seq; t->snd_wl2 = ack;
        t->state = TCP_ESTABLISHED;
        t->retries = 0;
        t->rtx_at = 0;
    }
    process_ack(t, seq, ack, win, dlen);
    if (t->state == TCP_CLOSED) goto out;
    if (t->state == TCP_TIME_WAIT) {                      /* a retransmitted FIN: ACK again */
        if (fl & F_FIN) { send_ack(t); t->tw_at = ng_now_ms() + TIME_WAIT_MS; }
        goto out;
    }
    /* 5: data and FIN */
    if (dlen || (fl & F_FIN)) {
        if (t->state == TCP_ESTABLISHED || t->state == TCP_FIN_WAIT_1 || t->state == TCP_FIN_WAIT_2)
            take_data(t, seq, d, dlen, fl & F_FIN);
        send_ack(t);
    }
    tcp_output(t);
out:
    reap();
}

/* ---- timers ------------------------------------------------------------ */
void tcp_tick(u64 now)
{
    for (tcp_pcb *t = tcp_pcbs; t; t = t->next) {
        if (t->tw_at && now >= t->tw_at && (t->state == TCP_TIME_WAIT || t->state == TCP_FIN_WAIT_2)) {
            set_closed(t, 0);
            continue;
        }
        if (!t->rtx_at || now < t->rtx_at) continue;
        if (t->state == TCP_SYN_SENT || t->state == TCP_SYN_RCVD) {
            if (++t->retries > SYN_TRIES) { set_closed(t, NET_ETIMEDOUT); continue; }
            t->rto = t->rto * 2 > RTO_MAX ? RTO_MAX : t->rto * 2;
            t->rtx_at = now + t->rto;
            send_syn(t);
        } else if (t->snd_una != t->snd_max) {            /* timeout: go back to snd_una */
            if (!t->snd_wnd && t->sbuf_len && t->retries < DATA_TRIES) {   /* persist: probe again */
                t->retries++;                             /* (an ACK with window 0 resets it) */
                send_seg(t, t->snd_una, F_ACK, 0, 1);
                t->rto = t->rto * 2 > RTO_MAX ? RTO_MAX : t->rto * 2;
                t->rtx_at = now + t->rto;
                continue;
            }
            if (++t->retries > DATA_TRIES) {
                nbuf nb;
                nb_init(&nb);
                xmit(&t->lip, &t->rip, t->scope, t->lport, t->rport, t->snd_nxt, 0, F_RST, 0, NULL, 0, &nb);
                set_closed(t, NET_ETIMEDOUT);
                continue;
            }
            u32 flight = t->snd_max - t->snd_una;
            t->ssthresh = flight / 2 > 2u * t->mss ? flight / 2 : 2u * t->mss;
            t->cwnd = t->mss;
            t->rto = t->rto * 2 > RTO_MAX ? RTO_MAX : t->rto * 2;
            t->snd_nxt = t->snd_una;
            t->fin_sent = 0;
            t->timing = 0;
            t->dupacks = 0;
            t->rtx_at = now + t->rto;
            tcp_output(t);
        } else if (t->sbuf_len && !t->snd_wnd) {          /* zero window probe: one byte */
            send_seg(t, t->snd_nxt, F_ACK, 0, 1);
            t->snd_nxt++;
            if (SEQ_GT(t->snd_nxt, t->snd_max)) t->snd_max = t->snd_nxt;
            t->rtx_at = now + t->rto;
        } else t->rtx_at = 0;
    }
    reap();
}
