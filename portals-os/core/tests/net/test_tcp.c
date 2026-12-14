/*
 * test_tcp.c - the TCP state machine over a fake link with loss, reordering
 * and duplication. Two interfaces (A 10.0.0.1, B 10.0.0.2) of one stack
 * are wired back to back; the fake clock moves 1 ms per step.
 *
 * Each scenario: B listens, A connects; A sends 1 MB and B sends 256 KB at
 * the same time; both must arrive intact and in order; then both close and
 * the connections must end (TIME_WAIT -> CLOSED, memory freed).
 * The same over IPv6 (2001:db8::1 -> 2001:db8::2, neighbour discovery on
 * the same lossy link, a dual-stack listener), and TCP over ::1.
 */
#include "../../net/net.h"

extern u64 host_now;
static int failures;
#define CHECK(cond, ...) do { if (cond) printf("PASS " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

/* ---- the fake link -------------------------------------------------------- */
typedef struct frame { struct frame *next; int len; u64 due; u8 data[]; } frame;
static frame *q[2];                         /* q[0]: to A, q[1]: to B */
static int loss_pct, reorder_pct, dup_pct;
static u32 seed = 1;
static int rnd(int n) { seed = seed * 1103515245u + 12345u; return (int)((seed >> 16) % (u32)n); }
static long sent_frames, lost_frames;

static void enqueue(int to, const void *f, int len, u64 delay)
{
    frame *fr = malloc(sizeof *fr + (size_t)len);
    fr->len = len; fr->due = host_now + delay; fr->next = NULL;
    memcpy(fr->data, f, (size_t)len);
    frame **pp = &q[to];
    while (*pp) pp = &(*pp)->next;
    *pp = fr;
}

static int link_tx(netif *n, const void *f, int len)
{
    int to = n->name[0] == 'A' ? 1 : 0;
    sent_frames++;
    if (rnd(100) < loss_pct) { lost_frames++; return 0; }
    enqueue(to, f, len, rnd(100) < reorder_pct ? 3 + (u64)rnd(5) : 1);   /* late = reordered */
    if (rnd(100) < dup_pct) enqueue(to, f, len, 2);
    return 0;
}

static netif A = { .name = "A", .mac = { 2, 0, 0, 0, 0, 1 }, .tx = link_tx };
static netif B = { .name = "B", .mac = { 2, 0, 0, 0, 0, 2 }, .tx = link_tx };

static void link_poll(netif *n)
{
    int me = n == &A ? 0 : 1;
    for (frame **pp = &q[me]; *pp; ) {
        frame *f = *pp;
        if (f->due > host_now) { pp = &f->next; continue; }
        *pp = f->next;
        net_input(n, f->data, f->len);
        free(f);
    }
}

static void step(void) { host_now++; net_poll(); }

/* ---- one scenario ------------------------------------------------------------ */
static u8 pattern(u32 i, u32 salt) { return (u8)((i * 2654435761u + salt) >> 13); }

static void scenario6(const char *name, int loss, int reorder, int dup, const ip6_addr *dst)
{
    loss_pct = loss; reorder_pct = reorder; dup_pct = dup;
    sent_frames = lost_frames = 0;
    const u32 AB = 1 << 20, BA = 256 << 10;
    tcp_pcb *l = tcp_new();
    l->fam = NET_FAM_V4 | NET_FAM_V6;                    /* dual stack: takes both kinds of SYN */
    tcp_bind6(l, NULL, 7000);
    tcp_listen(l, 4);
    tcp_pcb *a = tcp_new(), *b = NULL;
    int r = tcp_connect6(a, dst, 7000, 0);
    u16 mss_expect = ip6_is_v4(dst) ? 1460 : 1440;
    int mss_ok = 1;
    u32 a_sent = 0, b_sent = 0, a_got = 0, b_got = 0;
    int bad = 0, a_eof = 0, b_eof = 0, a_closed = 0, b_closed = 0;
    u8 buf[4096];
    u64 start = host_now;
    while (host_now - start < 600000 && !(a_eof && b_eof)) {
        step();
        if (!b && (b = tcp_accept(l)) != NULL) mss_ok = a->mss == mss_expect && b->mss == mss_expect && ip6_is_v4(&b->rip) == ip6_is_v4(dst);
        if (a->state >= TCP_ESTABLISHED) {
            while (a_sent < AB) {
                u32 n = AB - a_sent < sizeof buf ? AB - a_sent : sizeof buf;
                for (u32 i = 0; i < n; i++) buf[i] = pattern(a_sent + i, 1);
                int w = tcp_write(a, buf, (int)n);
                if (w <= 0) break;
                a_sent += (u32)w;
            }
            if (a_sent == AB && !a_closed) { tcp_shutdown(a); a_closed = 1; }
            int n;
            while ((n = tcp_read(a, buf, sizeof buf)) > 0) {
                for (int i = 0; i < n; i++) if (buf[i] != pattern(a_got + (u32)i, 2)) bad++;
                a_got += (u32)n;
            }
            if (n == 0) a_eof = 1;
        }
        if (b) {
            while (b_sent < BA) {
                u32 n = BA - b_sent < sizeof buf ? BA - b_sent : sizeof buf;
                for (u32 i = 0; i < n; i++) buf[i] = pattern(b_sent + i, 2);
                int w = tcp_write(b, buf, (int)n);
                if (w <= 0) break;
                b_sent += (u32)w;
            }
            if (b_sent == BA && !b_closed) { tcp_shutdown(b); b_closed = 1; }
            int n;
            while ((n = tcp_read(b, buf, sizeof buf)) > 0) {
                for (int i = 0; i < n; i++) if (buf[i] != pattern(b_got + (u32)i, 1)) bad++;
                b_got += (u32)n;
            }
            if (n == 0) b_eof = 1;
        }
    }
    u64 took = host_now - start;
    CHECK(r == 0 && b && a_got == BA && b_got == AB && !bad && a_eof && b_eof && mss_ok,
          "%-28s data intact both ways (1 MB + 256 KB in %llu ms simulated, %ld frames, %ld lost)",
          name, (unsigned long long)took, sent_frames, lost_frames);
    tcp_close(a);
    if (b) tcp_close(b);
    tcp_close(l);
    for (int i = 0; i < 300000 && tcp_pcbs; i++) step();             /* FIN handshake + TIME_WAIT */
    CHECK(!tcp_pcbs, "%-28s both sides closed and freed", name);
    while (tcp_pcbs) tcp_abort(tcp_pcbs);
}

static void scenario(const char *name, int loss, int reorder, int dup)
{
    ip6_addr b = ip6_from_v4(IP4(10, 0, 0, 2));
    scenario6(name, loss, reorder, dup, &b);
}

int main(void)
{
    net_init();
    net_local_shortcut = 0;              /* A and B are "ours", but must talk over the wire */
    A.ip = IP4(10, 0, 0, 1); B.ip = IP4(10, 0, 0, 2);
    A.mask = B.mask = IP4(255, 255, 255, 0);
    A.poll = B.poll = link_poll;
    net_add_if(&A);
    net_add_if(&B);

    scenario("clean link", 0, 0, 0);
    scenario("5% loss", 5, 0, 0);
    scenario("20% reordering", 0, 20, 0);
    scenario("10% duplicates", 0, 0, 10);
    scenario("5% loss + 10% reorder + dup", 5, 10, 5);
    scenario("15% loss", 15, 0, 0);

    /* IPv6: global addresses on both, the prefix on-link; DAD first */
    ip6_addr a6, b6, pfx;
    ip6_parse("2001:db8::1", &a6); ip6_parse("2001:db8::2", &b6); ip6_parse("2001:db8::", &pfx);
    ip6_add_addr(&A, &a6, 64, A6F_STATIC, IP6_FOREVER, IP6_FOREVER);
    ip6_add_addr(&B, &b6, 64, A6F_STATIC, IP6_FOREVER, IP6_FOREVER);
    A.ip6.prefix[0].prefix = B.ip6.prefix[0].prefix = pfx;
    A.ip6.prefix[0].plen = B.ip6.prefix[0].plen = 64;
    A.ip6.prefix[0].until = B.ip6.prefix[0].until = IP6_FOREVER;
    for (int i = 0; i < 3000; i++) step();
    CHECK(ip6_is_local(&a6) && ip6_is_local(&b6), "IPv6: 2001:db8::1 and ::2 past DAD");
    scenario6("IPv6 clean link", 0, 0, 0, &b6);
    scenario6("IPv6 5% loss", 5, 0, 0, &b6);
    scenario6("IPv6 20% reordering", 0, 20, 0, &b6);
    scenario6("IPv6 loss + reorder + dup", 5, 10, 5, &b6);
    scenario6("IPv6 15% loss", 15, 0, 0, &b6);
    ip6_addr bll;
    ip6_linklocal(&B, &bll);
    loss_pct = reorder_pct = dup_pct = 0;
    tcp_pcb *ll_l = tcp_new(), *ll_c = tcp_new(), *ll_s = NULL;
    ll_l->fam = NET_FAM_V6;
    tcp_bind6(ll_l, NULL, 7005); tcp_listen(ll_l, 1);
    int llr = tcp_connect6(ll_c, &bll, 7005, (u32)A.ifindex);
    for (int i = 0; i < 3000 && !ll_s; i++) { step(); ll_s = tcp_accept(ll_l); }
    CHECK(llr == 0 && ll_s && ll_c->state == TCP_ESTABLISHED && ip6_is_ll(&ll_c->lip) && ll_s->scope == (u32)B.ifindex,
          "TCP to a link-local address with a scope id");
    tcp_abort(ll_c); if (ll_s) tcp_abort(ll_s); tcp_close(ll_l);

    /* connection refused: nobody listens on port 7001 */
    loss_pct = reorder_pct = dup_pct = 0;
    tcp_pcb *c = tcp_new();
    tcp_connect(c, IP4(10, 0, 0, 2), 7001);
    for (int i = 0; i < 100; i++) step();
    CHECK(c->state == TCP_CLOSED && c->err == NET_ECONNREFUSED, "connect to a closed port: ECONNREFUSED");
    tcp_close(c);

    /* connect timeout: everything is lost */
    loss_pct = 100;
    c = tcp_new();
    tcp_connect(c, IP4(10, 0, 0, 2), 7000);
    for (int i = 0; i < 200000 && c->state != TCP_CLOSED; i++) step();
    CHECK(c->err == NET_ETIMEDOUT, "SYN never answered: ETIMEDOUT after backoff");
    tcp_close(c);
    loss_pct = 0;

    /* the peer resets an established connection */
    tcp_pcb *l = tcp_new();
    tcp_bind(l, 0, 7002); tcp_listen(l, 1);
    c = tcp_new();
    tcp_connect(c, IP4(10, 0, 0, 2), 7002);
    tcp_pcb *s = NULL;
    for (int i = 0; i < 100 && !s; i++) { step(); s = tcp_accept(l); }
    tcp_abort(s);
    for (int i = 0; i < 100; i++) step();
    char x;
    CHECK(c->state == TCP_CLOSED && tcp_read(c, &x, 1) == NET_ECONNRESET, "RST from the peer: ECONNRESET");
    tcp_close(c); tcp_close(l);

    /* zero window: the receiver reads nothing for 10 minutes; the sender must keep probing */
    l = tcp_new();
    tcp_bind(l, 0, 7004); tcp_listen(l, 1);
    c = tcp_new();
    tcp_connect(c, IP4(10, 0, 0, 2), 7004);
    s = NULL;
    for (int i = 0; i < 100 && !s; i++) { step(); s = tcp_accept(l); }
    static u8 zbuf[200000], zgot[200000];
    for (u32 i = 0; i < sizeof zbuf; i++) zbuf[i] = pattern(i, 3);
    u32 zs = 0, zr = 0;
    for (int i = 0; i < 600000; i++) {                    /* 10 minutes, not reading */
        step();
        if (zs < sizeof zbuf) { int w = tcp_write(c, zbuf + zs, (int)(sizeof zbuf - zs)); if (w > 0) zs += (u32)w; }
    }
    int alive = c->state == TCP_ESTABLISHED && s && s->state == TCP_ESTABLISHED;
    for (int i = 0; i < 100000 && zr < sizeof zbuf; i++) {
        step();
        if (zs < sizeof zbuf) { int w = tcp_write(c, zbuf + zs, (int)(sizeof zbuf - zs)); if (w > 0) zs += (u32)w; }
        int k = tcp_read(s, zgot + zr, (int)(sizeof zgot - zr));
        if (k > 0) zr += (u32)k;
    }
    CHECK(alive && zr == sizeof zbuf && !memcmp(zbuf, zgot, sizeof zbuf), "zero window for 10 min: connection kept, 200 KB intact after");
    tcp_close(s); tcp_close(c); tcp_close(l);

    /* loopback: 127.0.0.1 */
    net_local_shortcut = 1;
    l = tcp_new(); tcp_bind(l, 0, 7003); tcp_listen(l, 1);
    c = tcp_new();
    tcp_connect(c, IP4(127, 0, 0, 1), 7003);
    s = NULL;
    for (int i = 0; i < 100 && !s; i++) { step(); s = tcp_accept(l); }
    tcp_write(c, "over loopback", 13);
    char got[32] = { 0 };
    for (int i = 0; i < 100; i++) step();
    int n = s ? tcp_read(s, got, sizeof got) : -1;
    CHECK(n == 13 && !memcmp(got, "over loopback", 13), "TCP over loopback (127.0.0.1)");
    if (s) tcp_close(s);
    tcp_close(c); tcp_close(l);

    /* loopback: ::1, and a v6-only listener refusing IPv4 */
    l = tcp_new(); l->fam = NET_FAM_V6; tcp_bind6(l, NULL, 7006); tcp_listen(l, 1);
    c = tcp_new();
    tcp_connect6(c, &ip6_loopback, 7006, 0);
    s = NULL;
    for (int i = 0; i < 100 && !s; i++) { step(); s = tcp_accept(l); }
    tcp_write(c, "over ::1", 8);
    for (int i = 0; i < 100; i++) step();
    memset(got, 0, sizeof got);
    n = s ? tcp_read(s, got, sizeof got) : -1;
    CHECK(n == 8 && !memcmp(got, "over ::1", 8) && ip6_is_loopback(&s->rip), "TCP over loopback (::1)");
    tcp_pcb *c4 = tcp_new();
    tcp_connect(c4, IP4(127, 0, 0, 1), 7006);
    for (int i = 0; i < 100; i++) step();
    CHECK(c4->state == TCP_CLOSED && c4->err == NET_ECONNREFUSED, "an IPv6-only listener does not take IPv4 (connection refused)");
    tcp_close(c4);
    if (s) tcp_close(s);
    tcp_close(c); tcp_close(l);

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
