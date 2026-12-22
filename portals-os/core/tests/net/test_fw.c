/*
 * test_fw.c - the inbound packet filter (net/fw.c) on a fake link: SYNs to a
 * kernel listener and to a program's listener without and with rules, block
 * rules, stealth for closed ports, UDP related/unsolicited, our own address
 * (loopback rule), ICMP echo, the log and the state as user mode reads it.
 */
#include "../../net/sock.h"
#include "../../net/sock_sys.h"

static int failures;
#define CHECK(cond, ...) do { if (cond) printf("PASS " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

static u8 sent[32][1600];
static int sent_len[32], nsent;
static int cap_tx(netif *n, const void *f, int len) { (void)n; memcpy(sent[nsent % 32], f, (size_t)len); sent_len[nsent++ % 32] = len; return 0; }
static netif nic = { .name = "eth0", .driver = "test", .mac = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, .tx = cap_tx };

/* an Ethernet + IPv4 frame from src to us carrying proto/payload */
static int frame(u8 *f, u32 src, u32 dst, u8 proto, const u8 *p, int plen)
{
    static const u8 peer_mac[6] = { 2, 0, 0, 0, 0, 2 };
    memcpy(f, nic.mac, 6); memcpy(f + 6, peer_mac, 6); f[12] = 8; f[13] = 0;
    u8 *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45; put16(ip + 2, (u16)(20 + plen)); ip[8] = 64; ip[9] = proto;
    put32(ip + 12, src); put32(ip + 16, dst);
    put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
    memcpy(ip + 20, p, (size_t)plen);
    return 14 + 20 + plen;
}
static void send_tcp(u32 src, u16 sport, u16 dport, u8 flags)
{
    u8 t[20] = { 0 }, f[100];
    put16(t, sport); put16(t + 2, dport); put32(t + 4, 1000); t[12] = 5 << 4; t[13] = flags; put16(t + 14, 8192);
    put16(t + 16, csum_fold(csum_add(csum_pseudo(src, nic.ip, IP_TCP, 20), t, 20)));
    net_input(&nic, f, frame(f, src, nic.ip, IP_TCP, t, 20));
}
static void udp_dg(u32 src, u16 sport, u16 dport)
{
    u8 u[12], f[100];
    put16(u, sport); put16(u + 2, dport); put16(u + 4, 12); put16(u + 6, 0); memcpy(u + 8, "ping", 4);
    put16(u + 6, csum_fold(csum_add(csum_pseudo(src, nic.ip, IP_UDP, 12), u, 12)));
    net_input(&nic, f, frame(f, src, nic.ip, IP_UDP, u, 12));
}
/* the TCP flags of the last frame we sent, or -1 */
static int last_tcp_flags(int before)
{
    if (nsent == before) return -1;
    const u8 *f = sent[(nsent - 1) % 32];
    return f[12] == 8 && f[13] == 0 && f[14 + 9] == IP_TCP ? f[14 + 20 + 13] : -2;
}

int main(void)
{
    net_init();
    nic.ip = IP4(10, 0, 0, 1); nic.mask = IP4(255, 255, 255, 0); nic.gw = IP4(10, 0, 0, 254);
    net_add_if(&nic);
    u8 arp[60] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 2, 0, 0, 0, 0, 2, 0x08, 0x06,
                   0, 1, 8, 0, 6, 4, 0, 2, 2, 0, 0, 0, 0, 2, 10, 0, 0, 2,
                   0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 10, 0, 0, 1 };
    net_input(&nic, arp, 60);                     /* 10.0.0.2 is 02:00:00:00:00:02 */
    fw_enabled = 1;
    const u32 peer = IP4(10, 0, 0, 2);
    enum { SYN = 2, ACK = 16, RST = 4 };

    tcp_pcb *kern = tcp_new();                    /* the kernel's own service (echod) */
    tcp_bind(kern, 0, 7); tcp_listen(kern, 4);
    int b = nsent;
    send_tcp(peer, 40000, 7, SYN);
    CHECK(last_tcp_flags(b) == (SYN | ACK), "a kernel service gets its SYN (SYN+ACK sent)");

    tcp_pcb *prog = tcp_new();                    /* a program's listener */
    tcp_bind(prog, 0, 5555); tcp_listen(prog, 4);
    strcpy(prog->app, "fwtest.exe");
    fw_listen_notice(IP_TCP, 5555, prog->app);
    b = nsent;
    send_tcp(peer, 40001, 5555, SYN);
    CHECK(nsent == b && prog->pending == 0, "a program's listener without a rule: the SYN is dropped silently");

    u8 st[8192];
    int n = fw_get_state(st, sizeof st);
    fw_state_hdr h;
    memcpy(&h, st, sizeof h);
    const char *log = (const char *)st + sizeof h;
    int saw_listen = 0, saw_block = 0;
    for (u32 i = 0; i < h.nlog; i++) {
        if (strstr(log, "fwtest.exe listens on TCP port 5555")) saw_listen = 1;
        if (strstr(log, "blocked inbound TCP 10.0.0.2:40001 -> port 5555 (fwtest.exe)")) saw_block = 1;
        log += strlen(log) + 1;
    }
    CHECK(n > 0 && saw_listen && saw_block && h.blocked == 1, "the log tells about the listener and the dropped SYN");

    fw_rule r[2];
    memset(r, 0, sizeof r);
    strcpy(r[0].name, "fwtest"); r[0].action = FW_ALLOW; r[0].proto = IP_TCP; r[0].port_lo = r[0].port_hi = 5555; strcpy(r[0].app, "FWTEST.EXE");
    fw_set_rules(r, 1, 1);
    b = nsent;
    send_tcp(peer, 40002, 5555, SYN);
    CHECK(last_tcp_flags(b) == (SYN | ACK) && prog->pending == 1, "after an allow rule for fwtest.exe (any case): SYN+ACK");

    strcpy(r[1].name, "no-echo"); r[1].action = FW_BLOCK; r[1].proto = 0; r[1].port_lo = 1; r[1].port_hi = 10; strcpy(r[1].app, "*");
    fw_set_rules(r, 2, 1);
    b = nsent;
    send_tcp(peer, 40003, 7, SYN);
    CHECK(nsent == b, "a block rule (ports 1-10, any program) wins over the kernel default");

    b = nsent;
    send_tcp(peer, 40004, 9999, SYN);
    CHECK(nsent == b, "a closed port: no RST (stealth)");
    fw_get_state(st, sizeof st);
    memcpy(&h, st, sizeof h);
    u64 blocked_before = h.blocked;
    b = nsent;
    send_tcp(nic.ip, 40005, 9999, SYN);           /* the RST goes back over lo */
    fw_get_state(st, sizeof st);
    memcpy(&h, st, sizeof h);
    CHECK(h.blocked == blocked_before, "from our own address: not filtered (loopback rule)");
    fw_enabled = 0;
    b = nsent;
    send_tcp(peer, 40006, 9999, SYN);
    CHECK(last_tcp_flags(b) == (RST | ACK), "firewall off: RST again");
    fw_enabled = 1;

    udp_pcb *srv = udp_new();                     /* a program's UDP server: unsolicited */
    udp_bind(srv, 0, 6000);
    strcpy(srv->app, "srv.exe");
    udp_dg(peer, 50000, 6000);
    CHECK(srv->qbytes == 0, "UDP to a program's socket that never sent: dropped");
    udp_pcb *cli = udp_new();                     /* a client: what comes back is related */
    udp_bind(cli, 0, 6001);
    strcpy(cli->app, "cli.exe");
    udp_sendto(cli, "q", 1, peer, 53);
    udp_dg(peer, 53, 6001);
    CHECK(cli->qbytes == 4, "UDP answer to a socket that sent: delivered (related)");
    r[1].action = FW_ALLOW; r[1].proto = IP_UDP; r[1].port_lo = r[1].port_hi = 6000; strcpy(r[1].app, "srv.exe");
    fw_set_rules(r, 2, 1);
    udp_dg(peer, 50001, 6000);
    CHECK(srv->qbytes == 4, "UDP with an allow rule: delivered");

    u8 echo[12] = { 8, 0, 0, 0, 0x12, 0x34, 0, 1, 'a', 'b', 'c', 'd' }, f[100];
    put16(echo + 2, csum_fold(csum_add(0, echo, 12)));
    b = nsent;
    net_input(&nic, f, frame(f, peer, nic.ip, IP_ICMP, echo, 12));
    CHECK(nsent == b + 1 && sent[b % 32][14 + 9] == IP_ICMP && sent[b % 32][14 + 20] == 0, "ICMP echo is answered");
    printf("ok: %d failure(s)\n", failures);
    return failures != 0;
}
