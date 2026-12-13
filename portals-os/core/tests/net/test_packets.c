/*
 * test_packets.c - golden-byte tests for what the stack builds and parses:
 * checksums, ARP, IPv4 + UDP, a TCP SYN, DHCP messages, DNS query/answer.
 * The expected bytes were computed independently (Python struct/checksum).
 */
#include "../../net/net.h"

extern u64 host_now;
extern u32 host_random_fixed;
static int failures;

#define CHECK(cond, ...) do { if (cond) printf("PASS " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

/* A fake NIC that records what it sends. */
static u8 sent[16][1600];
static int sent_len[16], nsent;
static int cap_tx(netif *n, const void *f, int len) { (void)n; memcpy(sent[nsent % 16], f, (size_t)len); sent_len[nsent++ % 16] = len; return 0; }
static netif nic = { .name = "eth0", .driver = "test", .mac = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, .tx = cap_tx };

static int hexeq(const u8 *got, const char *hex, int len)
{
    for (int i = 0; i < len; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1 || got[i] != v) {
            printf("  byte %d: got %02x, want %.2s\n", i, got[i], hex + 2 * i);
            return 0;
        }
    }
    return 1;
}

int main(void)
{
    /* checksum: the classic RFC 1071-style example header */
    static const u8 iph[20] = { 0x45, 0, 0, 0x73, 0, 0, 0x40, 0, 0x40, 0x11, 0, 0, 0xc0, 0xa8, 0, 1, 0xc0, 0xa8, 0, 0xc7 };
    CHECK(csum_fold(csum_add(0, iph, 20)) == 0xb861, "ipv4 header checksum 0xb861");
    u32 ip;
    char buf[16];
    CHECK(ip_parse("10.0.2.15", &ip) && ip == IP4(10, 0, 2, 15) && !strcmp(ip_str(ip, buf), "10.0.2.15"), "ip_parse/ip_str");
    CHECK(!ip_parse("10.0.2", &ip) && !ip_parse("1.2.3.256", &ip) && !ip_parse("a.b.c.d", &ip), "ip_parse rejects bad text");

    net_init();
    nic.ip = IP4(10, 0, 0, 1); nic.mask = IP4(255, 255, 255, 0); nic.gw = IP4(10, 0, 0, 254);
    net_add_if(&nic);

    /* ARP: sending to an unknown neighbour asks for it first */
    udp_pcb *u = udp_new();
    udp_bind(u, 0, 1234);
    CHECK(udp_sendto(u, "hello", 5, IP4(10, 0, 0, 2), 5678) == 5, "udp_sendto queues while ARP resolves");
    CHECK(nsent == 1 && sent_len[0] == 60 && hexeq(sent[0],
          "ffffffffffff" "525400123456" "0806" "0001" "0800" "06" "04" "0001"
          "525400123456" "0a000001" "000000000000" "0a000002", 42), "ARP request golden bytes");

    /* the ARP reply releases the waiting UDP datagram */
    u8 reply[60] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 2, 0, 0, 0, 0, 2, 0x08, 0x06,
                     0, 1, 8, 0, 6, 4, 0, 2, 2, 0, 0, 0, 0, 2, 10, 0, 0, 2,
                     0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 10, 0, 0, 1 };
    net_input(&nic, reply, 60);
    u8 mac[6];
    CHECK(arp_lookup(IP4(10, 0, 0, 2), mac) && mac[0] == 2 && mac[5] == 2, "ARP reply cached");
    CHECK(nsent == 2 && sent_len[1] == 60 && hexeq(sent[1],
          "020000000002" "525400123456" "0800"
          "4500" "0021" "0001" "4000" "4011" "26c9" "0a000001" "0a000002"
          "04d2" "162e" "000d" "8cff" "68656c6c6f", 47), "IPv4+UDP golden bytes (checksums 26c9, 8cff)");

    /* an ARP request for us gets a reply */
    u8 req[60] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 3, 0x08, 0x06,
                   0, 1, 8, 0, 6, 4, 0, 1, 2, 0, 0, 0, 0, 3, 10, 0, 0, 3,
                   0, 0, 0, 0, 0, 0, 10, 0, 0, 1 };
    net_input(&nic, req, 60);
    CHECK(nsent == 3 && hexeq(sent[2], "020000000003" "525400123456" "0806" "0001080006040002"
                                       "525400123456" "0a000001" "020000000003" "0a000003", 42), "ARP reply golden bytes");

    /* TCP SYN with MSS 1460 and window scale 0 */
    host_random_fixed = 0x01020304;
    tcp_pcb *t = tcp_new();
    tcp_bind(t, 0, 49152);
    tcp_connect(t, IP4(10, 0, 0, 2), 80);
    host_random_fixed = 0;
    CHECK(nsent == 4 && sent_len[3] == 14 + 20 + 28 && hexeq(sent[3] + 34,
          "c000" "0050" "01020304" "00000000" "70" "02" "ffff" "abc6" "0000" "020405b4" "01030300", 28),
          "TCP SYN golden bytes (checksum abc6)");
    /* SYN-ACK from the peer: we must ACK it and be ESTABLISHED */
    {
        u8 f[14 + 20 + 24] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 2, 0, 0, 0, 0, 2, 8, 0 };
        u8 *h = f + 14, *s = h + 20;
        h[0] = 0x45; put16(h + 2, 44); h[8] = 64; h[9] = 6; put32(h + 12, IP4(10, 0, 0, 2)); put32(h + 16, IP4(10, 0, 0, 1));
        put16(h + 10, csum_fold(csum_add(0, h, 20)));
        put16(s, 80); put16(s + 2, 49152); put32(s + 4, 1000); put32(s + 8, 0x01020305);
        s[12] = 6 << 4; s[13] = 0x12; put16(s + 14, 8192);
        s[20] = 2; s[21] = 4; put16(s + 22, 1200);
        put16(s + 16, csum_fold(csum_add(csum_pseudo(IP4(10, 0, 0, 2), IP4(10, 0, 0, 1), 6, 24), s, 24)));
        net_input(&nic, f, sizeof f);
        CHECK(t->state == TCP_ESTABLISHED && t->mss == 1200 && t->snd_wnd == 8192 && t->rcv_nxt == 1001,
              "SYN-ACK -> ESTABLISHED, peer MSS 1200 taken");
        CHECK(nsent == 5 && sent[4][34 + 13] == 0x10 && get32(sent[4] + 34 + 8) == 1001 && get32(sent[4] + 34 + 4) == 0x01020305,
              "ACK of the SYN-ACK");
        tcp_abort(t);
    }

    /* DHCP DISCOVER golden bytes (options part) */
    u8 m[400];
    int len = dhcp_build(m, 1, nic.mac, 0xdeadbeef, 0, 0, 0);
    CHECK(len == 300 && hexeq(m, "01010600deadbeef00008000", 12) && hexeq(m + 28, "525400123456", 6) &&
          hexeq(m + 236, "63825363" "350101" "3d0701525400123456" "0c07706f7274616c73" "3706010306333a3b" "ff", 4 + 3 + 9 + 9 + 8 + 1),
          "DHCP DISCOVER golden bytes");
    len = dhcp_build(m, 3, nic.mac, 0xdeadbeef, 0, IP4(10, 0, 2, 15), IP4(10, 0, 2, 2));
    CHECK(hexeq(m + 240, "350103" "3d0701525400123456" "32040a00020f" "36040a000202", 3 + 9 + 6 + 6), "DHCP REQUEST options (50, 54)");

    /* DHCP OFFER parse */
    memset(m, 0, sizeof m);
    m[0] = 2; put32(m + 4, 0xdeadbeef); put32(m + 16, IP4(10, 0, 2, 15)); put32(m + 236, 0x63825363);
    static const u8 opts[] = { 53, 1, 2, 1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 2, 2, 6, 4, 10, 0, 2, 3,
                               54, 4, 10, 0, 2, 2, 51, 4, 0, 1, 0x51, 0x80, 0, 255 };
    memcpy(m + 240, opts, sizeof opts);
    u32 yi, mask, gw, dns, server, lease;
    int type = dhcp_parse(m, 240 + (int)sizeof opts, 0xdeadbeef, &yi, &mask, &gw, &dns, &server, &lease);
    CHECK(type == 2 && yi == IP4(10, 0, 2, 15) && mask == IP4(255, 255, 255, 0) && gw == IP4(10, 0, 2, 2) &&
          dns == IP4(10, 0, 2, 3) && server == IP4(10, 0, 2, 2) && lease == 86400, "DHCP OFFER parse (1, 3, 6, 51, 53, 54)");
    CHECK(dhcp_parse(m, 240 + (int)sizeof opts, 0x12345678, &yi, &mask, &gw, &dns, &server, &lease) == -1, "DHCP wrong xid ignored");

    /* DNS query and an answer with a CNAME and compression pointers */
    len = dns_build_query(m, 0x1234, "www.example.com");
    CHECK(len == 33 && hexeq(m, "12340100000100000000000003777777076578616d706c6503636f6d0000010001", 33), "DNS query golden bytes");
    static const u8 ans[] = {
        0x12, 0x34, 0x81, 0x80, 0, 1, 0, 2, 0, 0, 0, 0,
        3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1,
        0xc0, 12, 0, 5, 0, 1, 0, 0, 0, 60, 0, 6, 3, 'c', 'd', 'n', 0xc0, 16,     /* CNAME cdn.example.com */
        0xc0, 45, 0, 1, 0, 1, 0, 0, 1, 0x2c, 0, 4, 93, 184, 216, 34 };          /* A 93.184.216.34, TTL 300 */
    u32 ttl;
    CHECK(dns_parse_answer(ans, sizeof ans, 0x1234, &ip, &ttl) == 0 && ip == IP4(93, 184, 216, 34) && ttl == 300,
          "DNS answer with CNAME + compression");
    u8 nx[sizeof ans];
    memcpy(nx, ans, sizeof ans); nx[3] = 0x83;
    CHECK(dns_parse_answer(nx, sizeof nx, 0x1234, &ip, &ttl) == NET_EHOSTUNREACH, "DNS NXDOMAIN");
    CHECK(dns_parse_answer(ans, 20, 0x1234, &ip, &ttl) == -1, "DNS truncated answer rejected");

    /* ICMP echo: a request to us is answered with the same payload */
    {
        u8 f[14 + 20 + 12] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 2, 0, 0, 0, 0, 2, 8, 0 };
        u8 *h = f + 14, *p = h + 20;
        h[0] = 0x45; put16(h + 2, 32); h[8] = 64; h[9] = 1; put32(h + 12, IP4(10, 0, 0, 2)); put32(h + 16, IP4(10, 0, 0, 1));
        put16(h + 10, csum_fold(csum_add(0, h, 20)));
        p[0] = 8; put16(p + 4, 7); put16(p + 6, 9); memcpy(p + 8, "ping", 4);
        put16(p + 2, csum_fold(csum_add(0, p, 12)));
        int before = nsent;
        net_input(&nic, f, sizeof f);
        u8 *r = sent[before % 16] + 34;
        CHECK(nsent == before + 1 && r[0] == 0 && get16(r + 4) == 7 && !memcmp(r + 8, "ping", 4) &&
              csum_fold(csum_add(0, r, 12)) == 0, "ICMP echo reply");
    }

    /* IPv4 fragments (out of order) are reassembled into one UDP datagram */
    {
        udp_pcb *v = udp_new();
        udp_bind(v, 0, 9999);
        u8 payload[2008];
        for (int i = 0; i < 2000; i++) payload[8 + i] = (u8)i;
        put16(payload, 1111); put16(payload + 2, 9999); put16(payload + 4, 2008); put16(payload + 6, 0);
        for (int part = 1; part >= 0; part--) {                 /* second half first */
            u8 f[14 + 20 + 1008] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56, 2, 0, 0, 0, 0, 2, 8, 0 };
            u8 *h = f + 14;
            int off = part * 1008, n = part ? 1000 : 1008;
            h[0] = 0x45; put16(h + 2, (u16)(20 + n)); put16(h + 4, 77);
            put16(h + 6, (u16)((part ? 0 : 0x2000) | off / 8)); h[8] = 64; h[9] = 17;
            put32(h + 12, IP4(10, 0, 0, 2)); put32(h + 16, IP4(10, 0, 0, 1));
            put16(h + 10, csum_fold(csum_add(0, h, 20)));
            memcpy(h + 20, payload + off, (size_t)n);
            net_input(&nic, f, 14 + 20 + n);
        }
        u8 got[2100];
        int n = udp_recvfrom(v, got, sizeof got, NULL, NULL);
        CHECK(n == 2000 && !memcmp(got, payload + 8, 2000), "IPv4 reassembly of 2 fragments (out of order)");
    }

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
