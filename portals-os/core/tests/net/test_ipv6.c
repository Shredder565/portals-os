/*
 * test_ipv6.c - IPv6 on the host: golden bytes (DAD, MLDv2, RS, NA, NS,
 * UDP, DHCPv6, AAAA, RFC 7217 ids: see golden6.py, which computes them
 * independently), router advertisements and SLAAC, the neighbour cache
 * state machine, DAD conflicts, temporary addresses, extension headers,
 * fragments both ways, path MTU, ICMPv6 errors, RFC 6724, DHCPv6 stateful
 * and stateless, address text.
 */
#include "../../net/net.h"

extern u64 host_now;
extern u32 host_random_fixed;
static int failures;
#define CHECK(cond, ...) do { if (cond) printf("PASS " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); failures++; } printf("\n"); } while (0)

#define G_DAD_NS "3333ff12345652540012345686dd6000000000183aff00000000000000000000000000000000ff0200000000000000000001ff1234568700c40200000000fe80000000000000505400fffe123456"
#define G_MLD "33330000001652540012345686dd600000000024000100000000000000000000000000000000ff0200000000000000000000000000163a000502000001008f003b220000000104000000ff0200000000000000000001ff123456"
#define G_RS "33330000000252540012345686dd6000000000103afffe80000000000000505400fffe123456ff020000000000000000000000000002850071b5000000000101525400123456"
#define G_NA "02000000009952540012345686dd6000000000203afffe80000000000000505400fffe123456fe80000000000000000000000000009988008b5260000000fe80000000000000505400fffe1234560201525400123456"
#define G_NS_RESOLVE "3333ff00009952540012345686dd6000000000203aff20010db800010000505400fffe123456ff0200000000000000000001ff000099870012800000000020010db80001000000000000000000990101525400123456"
#define G_UDP6 "02000000009952540012345686dd60000000000e114020010db800010000505400fffe12345620010db800010000000000000000009904d2162e000ec10068656c6c6f36"
#define G_IID_LL "fbdf3b71550bce72"
#define G_IID_G0 "2cc51ed73f49639e"
#define G_IID_G1 "4b8a013fcc0402ca"
#define G_SHA_ABC "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define G_DUID_LLT "000100012a2b2c2d525400123456"
#define G_SOLICIT "011234560001000a000300015254001234560008000200640003000c0012345600000000000000000006000400170018"
#define G_INFO_REQ "0babcdef0001000a000300015254001234560008000200000006000400170018"
#define G_REQUEST "031234570001000a000300015254001234560002000a00030001020000000099000800020000000300280012345600000000000000000005001820010db80001000000000000000d000100000000000000000006000400170018"
#define G_AAAA_QUERY "1234010000010000000000000469707636076578616d706c6503636f6d00001c0001"
#define G_ECHO "80004d481234000161626364"

/* ---- fake NICs that record what they send ----------------------------------------- */
#define RING 512
static u8 sent[RING][1700];
static int sent_len[RING], nsent;
static netif *sent_if[RING];
static int cap_tx(netif *n, const void *f, int len)
{
    memcpy(sent[nsent % RING], f, (size_t)len);
    sent_len[nsent % RING] = len;
    sent_if[nsent++ % RING] = n;
    return 0;
}
static int filter_calls;
static void cap_filter(netif *n) { (void)n; filter_calls++; }
static const u8 PEER_MAC[6] = { 2, 0, 0, 0, 0, 0x99 };
static netif nic = { .name = "eth0", .driver = "test", .mac = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, .tx = cap_tx, .set_rx_filter = cap_filter };
static netif nic2 = { .name = "eth1", .driver = "test", .mac = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, .tx = cap_tx };
static netif nic3 = { .name = "eth2", .driver = "test", .mac = { 0x52, 0x54, 0x00, 0x00, 0x00, 0x03 }, .tx = cap_tx };

static void run(int ms) { for (int i = 0; i < ms; i++) { host_now++; net_poll(); } }

static int hexeq(const u8 *got, int len, const char *hex)
{
    int n = (int)strlen(hex) / 2;
    if (len < n) { printf("  length %d, want %d\n", len, n); return 0; }
    for (int i = 0; i < n; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        if (got[i] != v) { printf("  byte %d: got %02x, want %.2s\n", i, got[i], hex + 2 * i); return 0; }
    }
    return len == n || (len == 60 && n < 60);
}

static void unhex(const char *hex, u8 *out) { for (int i = 0; hex[2 * i]; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); out[i] = (u8)v; } }
static ip6_addr A(const char *s) { ip6_addr a; if (!ip6_parse(s, &a)) printf("bad literal %s\n", s); return a; }

/* the first frame sent (from index from on, on nif) that is IPv6 with this next header / ICMPv6 type */
static int find(int from, netif *nif, int nh, int icmp_type)
{
    for (int i = from; i < nsent; i++) {
        u8 *f = sent[i % RING];
        if ((nif && sent_if[i % RING] != nif) || get16(f + 12) != ETH_IP6) continue;
        u8 *ip = f + 14, *p = ip + 40;
        int n = ip[6];
        if (n == 0) { n = p[0]; p += (p[1] + 1) * 8; }
        if (n == nh && (nh != IP6_ICMP || icmp_type < 0 || p[0] == icmp_type)) return i;
    }
    return -1;
}
static u8 *payload(int i) { u8 *ip = sent[i % RING] + 14, *p = ip + 40; if (ip[6] == 0) p += (p[1] + 1) * 8; return p; }

/* hand the stack a frame from the peer: IPv6 header + payload (proto nh) */
static void inject(netif *n, const u8 *dmac, const ip6_addr *src, const ip6_addr *dst, u8 nh, const u8 *p, int len, int hlim)
{
    static u8 f[2000];
    memcpy(f, dmac, 6); memcpy(f + 6, PEER_MAC, 6); put16(f + 12, ETH_IP6);
    u8 *ip = f + 14;
    put32(ip, 0x60000000); put16(ip + 4, (u16)len); ip[6] = nh; ip[7] = (u8)hlim;
    memcpy(ip + 8, src->b, 16); memcpy(ip + 24, dst->b, 16);
    memcpy(ip + 40, p, (size_t)len);
    net_input(n, f, 54 + len);
}

static void inject_icmp(netif *n, const u8 *dmac, const ip6_addr *src, const ip6_addr *dst, u8 *m, int len, int hlim)
{
    put16(m + 2, 0);
    put16(m + 2, csum_fold(csum_add(csum_pseudo6(src, dst, (u32)len, IP6_ICMP), m, (size_t)len)));
    inject(n, dmac, src, dst, IP6_ICMP, m, len, hlim);
}

static int udp6(u8 *u, const ip6_addr *src, const ip6_addr *dst, u16 sport, u16 dport, const void *data, int len)
{
    put16(u, sport); put16(u + 2, dport); put16(u + 4, (u16)(8 + len)); put16(u + 6, 0);
    memcpy(u + 8, data, (size_t)len);
    u16 c = csum_fold(csum_add(csum_pseudo6(src, dst, (u32)(8 + len), IP_UDP), u, (size_t)(8 + len)));
    put16(u + 6, c ? c : 0xFFFF);
    return 8 + len;
}

/* a neighbour solicitation from addr (with its link-layer address): the stack learns it */
static void teach(netif *n, const ip6_addr *from, const ip6_addr *target)
{
    u8 m[32] = { 135, 0 };
    memcpy(m + 8, target->b, 16); m[24] = 1; m[25] = 1; memcpy(m + 26, PEER_MAC, 6);
    ip6_addr dst;
    ip6_solicited_node(target, &dst);
    u8 dm[6];
    ip6_mcast_mac(&dst, dm);
    inject_icmp(n, dm, from, &dst, m, 32, 255);
}

static ip6_ifaddr *addr_with(netif *n, const char *prefix, int flags_set, int flags_clear)
{
    ip6_addr p = A(prefix);
    for (int i = 0; i < IP6_ADDRS; i++) {
        ip6_ifaddr *ia = &n->ip6.addr[i];
        if (ia->state != A6_FREE && ia->state != A6_DUPLICATE && ip6_prefix_match(&ia->addr, &p, 64) &&
            (ia->flags & flags_set) == flags_set && !(ia->flags & flags_clear)) return ia;
    }
    return NULL;
}

/* A router advertisement from fe80::99: prefix (L+A), MTU, RDNSS, DNSSL */
static void send_ra(netif *n, const char *prefix, u8 flags, u32 valid, u32 pref, int with_dns)
{
    u8 m[200] = { 134, 0 };
    m[4] = 64; m[5] = flags; put16(m + 6, 1800); put32(m + 8, 30000); put32(m + 12, 1000);
    int o = 16;
    m[o] = 1; m[o + 1] = 1; memcpy(m + o + 2, PEER_MAC, 6); o += 8;
    m[o] = 5; m[o + 1] = 1; put32(m + o + 4, 1400); o += 8;
    ip6_addr p = A(prefix);
    m[o] = 3; m[o + 1] = 4; m[o + 2] = 64; m[o + 3] = 0xC0; put32(m + o + 4, valid); put32(m + o + 8, pref);
    memcpy(m + o + 16, p.b, 16); o += 32;
    if (with_dns) {
        ip6_addr d = A("2001:db8::53");
        m[o] = 25; m[o + 1] = 3; put32(m + o + 4, 600); memcpy(m + o + 8, d.b, 16); o += 24;
        static const u8 dom[] = "\x07" "example" "\x03" "com";
        m[o] = 31; m[o + 1] = 3; put32(m + o + 4, 600); memcpy(m + o + 8, dom, 12); o += 24;
    }
    ip6_addr src = A("fe80::99");
    static const u8 allnodes_mac[6] = { 0x33, 0x33, 0, 0, 0, 1 };
    inject_icmp(n, allnodes_mac, &src, &ip6_all_nodes, m, o, 255);
}

static void dhcp_reply(netif *n, int type, u32 xid, const char *addr, u32 pref, u32 valid)
{
    u8 m[300], u[400];
    m[0] = (u8)type; m[1] = (u8)(xid >> 16); m[2] = (u8)(xid >> 8); m[3] = (u8)xid;
    int o = 4;
    u8 duid[10];
    int dl = dhcp6_duid(n->mac, 0, 0, duid);
    put16(m + o, 1); put16(m + o + 2, (u16)dl); memcpy(m + o + 4, duid, (size_t)dl); o += 4 + dl;
    put16(m + o, 2); put16(m + o + 2, 10); put16(m + o + 4, 3); put16(m + o + 6, 1); memcpy(m + o + 8, PEER_MAC, 6); o += 14;
    if (addr) {
        ip6_addr a = A(addr);
        put16(m + o, 3); put16(m + o + 2, 12 + 28); put32(m + o + 4, get32(n->mac + 2)); put32(m + o + 8, 1800); put32(m + o + 12, 2880);
        put16(m + o + 16, 5); put16(m + o + 18, 24); memcpy(m + o + 20, a.b, 16); put32(m + o + 36, pref); put32(m + o + 40, valid);
        o += 44;
    }
    ip6_addr d = A("2001:db8::5353");
    put16(m + o, 23); put16(m + o + 2, 16); memcpy(m + o + 4, d.b, 16); o += 20;
    ip6_addr src = A("fe80::99"), dst;
    ip6_linklocal(n, &dst);
    int ul = udp6(u, &src, &dst, 547, 546, m, o);
    inject(n, n->mac, &src, &dst, IP_UDP, u, ul, 64);
}

int main(void)
{
    char t[IP6_STRLEN];
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    host_now = 1000000;

    /* ---- address text, checksums, SHA-256 ------------------------------------------------- */
    static const struct { const char *in, *out; } txt[] = {
        { "2001:0db8:0000:0000:0000:ff00:0042:8329", "2001:db8::ff00:42:8329" }, { "::", "::" }, { "::1", "::1" },
        { "2001:db8:0:0:1:0:0:1", "2001:db8::1:0:0:1" }, { "2001:db8::", "2001:db8::" }, { "fe80::1:2", "fe80::1:2" },
        { "2001:DB8:0:1:1:1:1:1", "2001:db8:0:1:1:1:1:1" }, { "::ffff:10.0.2.15", "::ffff:10.0.2.15" },
        { "64:ff9b::192.0.2.33", "64:ff9b::c000:221" }, { "1:2:3:4:5:6:7::", "1:2:3:4:5:6:7:0" } };
    int ok = 1;
    for (unsigned i = 0; i < sizeof txt / sizeof txt[0]; i++) {
        ip6_addr a;
        if (!ip6_parse(txt[i].in, &a) || strcmp(ip6_str(&a, t), txt[i].out)) { printf("  %s -> %s\n", txt[i].in, t); ok = 0; }
    }
    CHECK(ok, "IPv6 text: parse + RFC 5952 output (10 cases)");
    static const char *bad[] = { "1::2::3", "12345::", ":1", "1:", "1:2:3:4:5:6:7:8:9", "::g", "1.2.3.4", "", ":::", "1:2:3:4:5:6:7:1.2.3.4" };
    ok = 1;
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) { ip6_addr a; if (ip6_parse(bad[i], &a)) { printf("  accepted %s\n", bad[i]); ok = 0; } }
    CHECK(ok, "IPv6 text: 10 malformed literals rejected");
    ip6_addr a6; u32 scope;
    CHECK(ip6_parse_scoped("fe80::1%3", &a6, &scope) && scope == 3 && ip6_is_ll(&a6), "scoped literal fe80::1%%3");
    u8 h[32];
    sha256("abc", 3, h);
    CHECK(hexeq(h, 32, G_SHA_ABC), "SHA-256(\"abc\")");
    {
        u8 e[12];
        unhex(G_ECHO, e);
        ip6_addr s = A("2001:db8::1"), d = A("2001:db8::2");
        CHECK(csum_fold(csum_add(csum_pseudo6(&s, &d, 12, IP6_ICMP), e, 12)) == 0, "ICMPv6 checksum over the pseudo header (golden echo)");
    }

    /* ---- interface start: groups, MLDv2, DAD, RS (EUI-64 ids, no temporaries) ------------------ */
    ip6_iid_mode = 0;
    ip6_use_temporary = 0;
    host_random_fixed = 1000;                             /* every random delay 0 */
    net_init();
    net_local_shortcut = 0;
    nic.ip = IP4(10, 0, 0, 1); nic.mask = IP4(255, 255, 255, 0); nic.gw = IP4(10, 0, 0, 254);
    net_add_if(&nic);
    ip6_addr ll = A("fe80::5054:ff:fe12:3456");
    ip6_ifaddr *lla = ip6_find_addr(&nic, &ll);
    static const u8 m_all[6] = { 0x33, 0x33, 0, 0, 0, 1 }, m_sn[6] = { 0x33, 0x33, 0xFF, 0x12, 0x34, 0x56 };
    CHECK(lla && lla->state == A6_TENTATIVE && nic.mcast_count == 2 && !memcmp(nic.mcast[0], m_all, 6) &&
          !memcmp(nic.mcast[1], m_sn, 6) && filter_calls >= 1 && nsent == 0,
          "link-local fe80::5054:ff:fe12:3456 tentative; NIC filter: all-nodes + solicited-node; nothing sent yet");
    run(20);
    int i = find(0, &nic, IP6_HOPOPT, -1);
    i = find(0, &nic, IP6_ICMP, 143);
    CHECK(i >= 0 && hexeq(sent[i % RING], sent_len[i % RING], G_MLD), "MLDv2 report golden bytes (from ::, hop-by-hop router alert)");
    i = find(0, &nic, IP6_ICMP, 135);
    CHECK(i >= 0 && hexeq(sent[i % RING], sent_len[i % RING], G_DAD_NS), "DAD neighbour solicitation golden bytes");
    int mark = nsent;
    run(1100);
    CHECK(lla->state == A6_PREFERRED, "link-local address preferred after DAD (1 s)");
    i = find(mark, &nic, IP6_ICMP, 133);
    CHECK(i >= 0 && hexeq(sent[i % RING], sent_len[i % RING], G_RS), "router solicitation golden bytes");
    CHECK(find(mark, &nic, IP6_ICMP, 143) >= 0, "MLDv2 report again from the link-local address");

    /* ---- neighbour solicitation for us -> advertisement ---------------------------------------------- */
    {
        u8 m[32] = { 135, 0 };
        memcpy(m + 8, ll.b, 16); m[24] = 1; m[25] = 1; memcpy(m + 26, PEER_MAC, 6);
        ip6_addr src = A("fe80::99"), dst;
        ip6_solicited_node(&ll, &dst);
        mark = nsent;
        inject_icmp(&nic, m_sn, &src, &dst, m, 32, 64);
        CHECK(nsent == mark, "neighbour solicitation with hop limit 64 ignored");
        inject_icmp(&nic, m_sn, &src, &dst, m, 32, 255);
        CHECK(nsent == mark + 1 && hexeq(sent[mark % RING], sent_len[mark % RING], G_NA), "neighbour advertisement golden bytes (S, O, target address)");
        nd_entry *e = nd6_lookup(&src, &nic);
        CHECK(e && e->state == ND_DELAY && !memcmp(e->mac, PEER_MAC, 6), "the soliciting neighbour is cached (STALE, DELAY once our NA used it)");
    }

    /* ---- router advertisement: router, prefix, MTU, RDNSS, DNSSL, SLAAC ------------------------------ */
    send_ra(&nic, "2001:db8:1::", 0, 7200, 3600, 1);
    ip6_addr g = A("2001:db8:1::5054:ff:fe12:3456"), rtr = A("fe80::99"), hop, s;
    ip6_ifaddr *ga = ip6_find_addr(&nic, &g);
    CHECK(nic.ip6.router[0].until > host_now && ip6_eq(&nic.ip6.router[0].addr, &rtr) && nic.ip6.mtu == 1400 &&
          ip6_eq(&nic.ip6.rdnss[0].addr, &(ip6_addr){ .b = { 0x20, 1, 0xd, 0xb8, [14] = 0, [15] = 0x53 } }) &&
          !strcmp(nic.ip6.dnssl[0].name, "example.com") && nic.ip6.prefix[0].plen == 64,
          "RA: default router, MTU 1400, on-link prefix, RDNSS 2001:db8::53, DNSSL example.com");
    CHECK(ga && ga->state == A6_TENTATIVE && (ga->flags & A6F_EUI64) && ga->valid_until == host_now + 7200000,
          "SLAAC (EUI-64): 2001:db8:1::5054:ff:fe12:3456 tentative, valid 7200 s");
    run(1100);
    CHECK(ga->state == A6_PREFERRED && nic.mcast_count == 2, "SLAAC address preferred; its solicited-node group is the link-local's one");
    ip6_addr far = A("2001:db8:2::1");
    netif *rn = ip6_route(&far, NULL, 0, &hop);
    CHECK(rn == &nic && ip6_eq(&hop, &rtr) && !ip6_src_for(&far, 0, &s) && ip6_eq(&s, &g), "off-link: via the router, source the SLAAC address");
    ip6_addr dnsv[4];
    int nd = dns_servers(dnsv, 4);
    CHECK(nd == 1 && !ip6_is_v4(&dnsv[0]), "the resolver knows the RDNSS server");

    /* ---- address resolution: NS, the waiting packet goes out after NA ----------------------------------- */
    ip6_addr nb = A("2001:db8:1::99");
    udp_pcb *u = udp_new();
    u->fam = NET_FAM_V6;
    udp_bind6(u, NULL, 1234);
    mark = nsent;
    CHECK(udp_sendto6(u, "hello6", 6, &nb, 5678, 0) == 6, "udp_sendto6 to an on-link neighbour");
    CHECK(nsent == mark + 1 && hexeq(sent[mark % RING], sent_len[mark % RING], G_NS_RESOLVE), "address resolution: NS golden bytes (from the SLAAC address)");
    {
        u8 m[32] = { 136, 0 };
        m[4] = 0x60; memcpy(m + 8, nb.b, 16); m[24] = 2; m[25] = 1; memcpy(m + 26, PEER_MAC, 6);
        inject_icmp(&nic, nic.mac, &nb, &g, m, 32, 255);
    }
    nd_entry *ne = nd6_lookup(&nb, &nic);
    CHECK(nsent == mark + 2 && hexeq(sent[(mark + 1) % RING], sent_len[(mark + 1) % RING], G_UDP6) && ne && ne->state == ND_REACHABLE,
          "NA: neighbour REACHABLE, the waiting UDP datagram sent (golden bytes, checksum c100)");
    run((int)nic.ip6.reachable + 20);
    CHECK(ne->state == ND_STALE, "REACHABLE -> STALE after ReachableTime");
    udp_sendto6(u, "x", 1, &nb, 5678, 0);
    CHECK(ne->state == ND_DELAY, "STALE -> DELAY when used");
    mark = nsent;
    run(5020);
    i = find(mark, &nic, IP6_ICMP, 135);
    CHECK(ne->state == ND_PROBE && i >= 0 && !memcmp(sent[i % RING], PEER_MAC, 6), "DELAY -> PROBE after 5 s: unicast NS");
    run(3100);
    CHECK(!nd6_lookup(&nb, &nic), "no answer to 3 probes: the entry is gone");

    /* ---- echo, extension headers, ICMPv6 errors ------------------------------------------------------------ */
    teach(&nic, &rtr, &ll);
    teach(&nic, &nb, &g);
    {
        u8 m[64] = { 128, 0 };
        put16(m + 4, 7); put16(m + 6, 9); memcpy(m + 8, "ping6", 5);
        mark = nsent;
        inject_icmp(&nic, nic.mac, &rtr, &ll, m, 13, 64);
        i = find(mark, &nic, IP6_ICMP, 129);
        u8 *r = i >= 0 ? payload(i) : NULL;
        ip6_addr rs, rd;
        if (r) { memcpy(rs.b, sent[i % RING] + 22, 16); memcpy(rd.b, sent[i % RING] + 38, 16); }
        CHECK(r && get16(r + 4) == 7 && !memcmp(r + 8, "ping6", 5) && ip6_eq(&rs, &ll) && ip6_eq(&rd, &rtr) &&
              csum_fold(csum_add(csum_pseudo6(&rs, &rd, 13, IP6_ICMP), r, 13)) == 0, "ICMPv6 echo reply (link-local, checksum)");
    }
    udp_pcb *v = udp_new();
    v->fam = NET_FAM_V6;
    udp_bind6(v, NULL, 9999);
    u8 dg[64];
    int dl = udp6(dg, &nb, &g, 4000, 9999, "hbh", 3);
    {
        u8 p[80] = { IP_UDP, 0, 1, 4, 0, 0, 0, 0 };          /* hop-by-hop: PadN(4) */
        memcpy(p + 8, dg, (size_t)dl);
        inject(&nic, nic.mac, &nb, &g, IP6_HOPOPT, p, 8 + dl, 64);
        char got[8] = { 0 };
        ip6_addr from;
        CHECK(udp_recvfrom6(v, got, sizeof got, &from, NULL, NULL) == 3 && !memcmp(got, "hbh", 3) && ip6_eq(&from, &nb),
              "hop-by-hop options (PadN) skipped, UDP delivered");
        mark = nsent;
        p[0] = IP_UDP; p[1] = 0; p[2] = 0x80; p[3] = 4;           /* destination option of type 10xxxxxx: drop + error */
        inject(&nic, nic.mac, &nb, &g, IP6_DSTOPT, p, 8 + dl, 64);
        i = find(mark, &nic, IP6_ICMP, 4);
        CHECK(i >= 0 && payload(i)[1] == 2 && get32(payload(i) + 4) == 42 && udp_recvfrom6(v, got, 8, NULL, NULL, NULL) == NET_EAGAIN,
              "unknown destination option (10xxxxxx): dropped, parameter problem code 2 pointer 42");
        u8 r[80] = { IP_UDP, 0, 0, 1 };                        /* routing type 0, segments left 1 */
        memcpy(r + 8, dg, (size_t)dl);
        mark = nsent;
        inject(&nic, nic.mac, &nb, &g, IP6_ROUTING, r, 8 + dl, 64);
        i = find(mark, &nic, IP6_ICMP, 4);
        CHECK(i >= 0 && payload(i)[1] == 0 && get32(payload(i) + 4) == 42, "routing header with segments left: parameter problem code 0 pointer 42");
        r[3] = 0;
        inject(&nic, nic.mac, &nb, &g, IP6_ROUTING, r, 8 + dl, 64);
        CHECK(udp_recvfrom6(v, got, 8, NULL, NULL, NULL) == 3, "routing header with no segments left: ignored, UDP delivered");
        mark = nsent;
        inject(&nic, nic.mac, &nb, &g, 253, dg, dl, 64);
        i = find(mark, &nic, IP6_ICMP, 4);
        CHECK(i >= 0 && payload(i)[1] == 1 && get32(payload(i) + 4) == 6, "unknown next header: parameter problem code 1 pointer 6");
        dl = udp6(dg, &nb, &g, 4000, 9998, "x", 1);
        mark = nsent;
        inject(&nic, nic.mac, &nb, &g, IP_UDP, dg, dl, 64);
        i = find(mark, &nic, IP6_ICMP, 1);
        CHECK(i >= 0 && payload(i)[1] == 4 && get16(payload(i) + 8 + 40 + 2) == 9998, "UDP to a closed port: destination unreachable code 4 (with our datagram)");
        dg[6] = dg[7] = 0;
        inject(&nic, nic.mac, &nb, &g, IP_UDP, dg, dl, 64);
        CHECK(nic.rx_dropped > 0, "UDP over IPv6 without a checksum dropped");
    }

    /* ---- fragments: reassembly (out of order, overlap, atomic, timeout) ---------------------------------- */
    {
        static u8 big[3008], data[3000];
        for (int k = 0; k < 3000; k++) data[k] = (u8)(k * 13);
        int bl = udp6(big, &nb, &g, 4000, 9999, data, 3000);
        int offs[3] = { 2464, 0, 1232 };
        for (int k = 0; k < 3; k++) {
            u8 f[1300];
            int off = offs[k], n = bl - off < 1232 ? bl - off : 1232;
            f[0] = IP_UDP; f[1] = 0; put16(f + 2, (u16)(off | (off + n < bl))); put32(f + 4, 0xABCD);
            memcpy(f + 8, big + off, (size_t)n);
            inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + n, 64);
        }
        static u8 got[3100];
        int n = udp_recvfrom6(v, got, sizeof got, NULL, NULL, NULL);
        CHECK(n == 3000 && !memcmp(got, data, 3000), "reassembly: 3 fragments out of order -> one 3000-byte datagram");
        u8 f[1300];
        f[0] = IP_UDP; f[1] = 0; put16(f + 2, 0 | 1); put32(f + 4, 0xABCE);
        memcpy(f + 8, big, 1232);
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + 1232, 64);
        put16(f + 2, 1224 | 1);                                                  /* overlaps the first by 8 bytes */
        memcpy(f + 8, big + 1224, 1232);
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + 1232, 64);
        put16(f + 2, 2464); memcpy(f + 8, big + 2464, (size_t)(bl - 2464));
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + bl - 2464, 64);
        put16(f + 2, 1232 | 1); memcpy(f + 8, big + 1232, 1232);
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + 1232, 64);
        CHECK(udp_recvfrom6(v, got, sizeof got, NULL, NULL, NULL) == NET_EAGAIN, "overlapping fragments: the datagram is dropped (RFC 5722)");
        dl = udp6(dg, &nb, &g, 4000, 9999, "atomic", 6);
        f[0] = IP_UDP; put16(f + 2, 0); put32(f + 4, 77); memcpy(f + 8, dg, (size_t)dl);
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + dl, 64);
        CHECK(udp_recvfrom6(v, got, sizeof got, NULL, NULL, NULL) == 6, "atomic fragment (offset 0, M 0) delivered as it is");
        put16(f + 2, 1); put32(f + 4, 78); memcpy(f + 8, big, 1232);
        inject(&nic, nic.mac, &nb, &g, IP6_FRAGMENT, f, 8 + 1232, 64);
        run(59000);
        teach(&nic, &nb, &g);
        mark = nsent;
        run(2000);
        i = find(mark, &nic, IP6_ICMP, 3);
        CHECK(i >= 0 && payload(i)[1] == 1, "reassembly timeout (60 s): time exceeded code 1");
    }

    /* ---- path MTU and sending fragments ------------------------------------------------------------------------ */
    {
        send_ra(&nic, "2001:db8:1::", 0, 7200, 3600, 0);      /* the router again (its address went STALE, still known) */
        u8 m[1300] = { 2, 0 };
        put32(m + 4, 1280);
        u8 *in = m + 8;                                         /* our original packet, as the router saw it */
        put32(in, 0x60000000); put16(in + 4, 1400); in[6] = IP_UDP; in[7] = 63;
        memcpy(in + 8, g.b, 16); memcpy(in + 24, far.b, 16);
        inject_icmp(&nic, nic.mac, &rtr, &g, m, 8 + 40 + 8, 64);
        CHECK(ip6_path_mtu(&far, 0) == 1280 && ip6_path_mtu(&nb, 0) == 1400, "packet too big: path MTU 1280 for that destination only");
        ip6_addr far2 = A("2001:db8:3::1");
        memcpy(in + 24, far2.b, 16);
        put32(m + 4, 600);
        inject_icmp(&nic, nic.mac, &rtr, &g, m, 8 + 40 + 8, 64);
        CHECK(ip6_path_mtu(&far2, 0) == 1280, "packet too big below 1280: clamped to 1280 (RFC 8201)");
        static u8 data[1400];
        for (int k = 0; k < 1400; k++) data[k] = (u8)k;
        mark = nsent;
        CHECK(udp_sendto6(u, data, 1400, &far, 7, 0) == 1400, "1400-byte UDP datagram over a 1280 path");
        int f1 = find(mark, &nic, IP6_FRAGMENT, -1), f2 = find(f1 + 1, &nic, IP6_FRAGMENT, -1);
        u8 *a = f1 >= 0 ? sent[f1 % RING] + 14 : NULL, *b = f2 >= 0 ? sent[f2 % RING] + 14 : NULL;
        int ok2 = a && b && sent_len[f1 % RING] == 14 + 1280 && get16(a + 40 + 2) == 1 && get16(b + 40 + 2) == 1232 &&
                  get32(a + 44) == get32(b + 44) && a[40] == IP_UDP && get16(a + 4) == 1240 && get16(b + 4) == 8 + 1408 - 1232;
        if (ok2) {
            static u8 whole[1408];
            memcpy(whole, a + 48, 1232); memcpy(whole + 1232, b + 48, 1408 - 1232);
            ok2 = !memcmp(whole + 8, data, 1400) && get16(whole + 4) == 1408 &&
                  csum_fold(csum_add(csum_pseudo6(&g, &far, 1408, IP_UDP), whole, 1408)) == 0;
        }
        CHECK(ok2, "sent as 2 fragments (1232 + 176 bytes, same id, M flag); together a valid UDP datagram");
    }

    /* ---- RFC 6724 destination order and source selection ---------------------------------------------------- */
    {
        ip6_addr l[2];
        l[0] = ip6_from_v4(IP4(10, 0, 0, 5)); l[1] = far;
        net_sort_dest(l, 2);
        CHECK(ip6_eq(&l[0], &far), "RFC 6724: global IPv6 (precedence 40) before IPv4 (35)");
        l[0] = ip6_from_v4(IP4(10, 0, 0, 5)); l[1] = A("fd99::1");
        net_sort_dest(l, 2);
        CHECK(ip6_is_v4(&l[0]), "RFC 6724: IPv4 before a ULA destination (precedence 3)");
        ip6_dad_transmits = 0;
        ip6_add_addr(&nic, &(ip6_addr){ .b = { 0xfd, 0, 0, 1, 0, 2, [15] = 5 } }, 64, A6F_STATIC, IP6_FOREVER, IP6_FOREVER);
        l[0] = ip6_from_v4(IP4(10, 0, 0, 5)); l[1] = A("fd00:1:2::9");
        net_sort_dest(l, 2);
        CHECK(!ip6_is_v4(&l[0]), "RFC 6724 10.6: a ULA in our own /48 before IPv4");
        l[0] = A("2001:db8:2::1"); l[1] = A("fe80::7");
        net_sort_dest(l, 2);
        CHECK(ip6_is_ll(&l[0]), "RFC 6724 rule 8: link-local (smaller scope) first");
        l[0] = ip6_from_v4(IP4(192, 168, 9, 9)); l[1] = A("::1");
        nic.gw = 0;
        net_sort_dest(l, 2);
        CHECK(ip6_is_loopback(&l[0]), "RFC 6724: ::1 first; an IPv4 address without a route last");
        nic.gw = IP4(10, 0, 0, 254);
        ip6_ifaddr *dep = ip6_add_addr(&nic, &(ip6_addr){ .b = { 0x20, 1, 0xd, 0xb8, 0, 2, [15] = 0x77 } }, 64, A6F_STATIC, IP6_FOREVER, 0);
        ip6_src_for(&far, 0, &s);
        CHECK(dep && dep->state == A6_DEPRECATED && ip6_eq(&s, &g), "source selection: a preferred address beats a deprecated one with a longer match");
        ip6_dad_transmits = 1;
    }

    /* ---- DNS: AAAA ------------------------------------------------------------------------------------------------- */
    {
        u8 m[300];
        int n = dns_build_query_type(m, 0x1234, "ipv6.example.com", DNS_AAAA);
        CHECK(hexeq(m, n, G_AAAA_QUERY), "AAAA query golden bytes");
        static const u8 ans[] = {
            0x12, 0x34, 0x81, 0x80, 0, 1, 0, 3, 0, 0, 0, 0,
            4, 'i', 'p', 'v', '6', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 28, 0, 1,
            0xc0, 12, 0, 5, 0, 1, 0, 0, 0, 60, 0, 6, 3, 'w', 'w', 'w', 0xc0, 17,
            0xc0, 46, 0, 28, 0, 1, 0, 0, 1, 0x2c, 0, 16, 0x20, 1, 0xd, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
            0xc0, 46, 0, 28, 0, 1, 0, 0, 0, 30, 0, 16, 0x20, 1, 0xd, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
        ip6_addr out[4];
        int cnt; u32 ttl;
        int r = dns_parse_answers(ans, sizeof ans, 0x1234, DNS_AAAA, out, 4, &cnt, &ttl);
        CHECK(r == 0 && cnt == 2 && out[0].b[15] == 1 && out[1].b[15] == 2 && ttl == 30, "AAAA answer: CNAME, two records, smallest TTL");
        static u8 nodata[34];
        memcpy(nodata, ans, 34); nodata[7] = 0;
        r = dns_parse_answers(nodata, 34, 0x1234, DNS_AAAA, out, 4, &cnt, &ttl);
        CHECK(r == 0 && cnt == 0, "AAAA: NODATA (no record, no error)");
        CHECK(dns_parse_answers(ans, sizeof ans, 0x1234, DNS_A, out, 4, &cnt, &ttl) == -1, "an AAAA answer is not taken for an A question");
        CHECK(dns_lookup("fe80::1", 0, out, 4, 100) == 1 && ip6_is_ll(&out[0]) && dns_lookup("10.1.2.3", 6, out, 4, 100) == NET_EAFNOSUPPORT,
              "dns_lookup: literals, family check");
        CHECK(dns_lookup("localhost", 0, out, 4, 100) == 2 && ip6_is_loopback(&out[0]) && ip6_is_v4(&out[1]), "localhost: ::1 and 127.0.0.1");
    }

    /* ---- loopback ::1 ------------------------------------------------------------------------------------------------ */
    net_local_shortcut = 1;
    CHECK(net_ping6(&ip6_loopback, 0, 16, 1000) >= 0 && net_ping6(&g, 0, 16, 1000) >= 0, "ping6 ::1 and our own address (over lo)");
    net_local_shortcut = 0;

    /* ---- RFC 7217 stable ids, temporary addresses, DAD conflicts ---------------------------------------------------- */
    ip6_iid_mode = 1;
    ip6_use_temporary = 1;
    host_random_fixed = 0;
    for (int k = 0; k < 16; k++) ip6_secret[k] = (u8)k;
    net_add_if(&nic2);
    ip6_addr ll2;
    ip6_ifaddr *ll2a = NULL;
    for (int k = 0; k < IP6_ADDRS; k++) if (nic2.ip6.addr[k].flags & A6F_LINKLOCAL) ll2a = &nic2.ip6.addr[k];
    ll2 = ll2a ? ll2a->addr : ip6_any;
    CHECK(ll2a && hexeq(ll2.b + 8, 8, G_IID_LL) && !(ll2a->flags & A6F_EUI64), "RFC 7217 link-local id golden (SHA-256 of prefix, MAC, counter, secret)");
    run(1100);
    send_ra(&nic2, "2001:db8:1::", 0, 86400, 14400, 0);
    ip6_ifaddr *st = addr_with(&nic2, "2001:db8:1::", A6F_AUTOCONF, A6F_TEMPORARY), *tp = addr_with(&nic2, "2001:db8:1::", A6F_TEMPORARY, 0);
    CHECK(st && hexeq(st->addr.b + 8, 8, G_IID_G0) && tp && tp->state == A6_TENTATIVE &&
          tp->pref_until <= host_now + 14400000ull && tp->valid_until <= host_now + 86400000ull,
          "SLAAC stable address (golden id) + a temporary one within the prefix lifetimes");
    {
        u8 m[24] = { 135, 0 };                                   /* someone else does DAD for our stable address */
        memcpy(m + 8, st->addr.b, 16);
        ip6_addr dst;
        ip6_solicited_node(&st->addr, &dst);
        u8 dm[6];
        ip6_mcast_mac(&dst, dm);
        ip6_addr old = st->addr;
        inject_icmp(&nic2, dm, &ip6_any, &dst, m, 24, 255);
        ip6_ifaddr *st2 = addr_with(&nic2, "2001:db8:1::", A6F_AUTOCONF, A6F_TEMPORARY);
        CHECK(st2 && hexeq(st2->addr.b + 8, 8, G_IID_G1) && st2->dad_counter == 1 && st2->state == A6_TENTATIVE && !ip6_find_addr(&nic2, &old),
              "DAD conflict (NS from ::): stable address regenerated with DAD_Counter 1 (golden id)");
        u8 n[32] = { 136, 0 };                                   /* a neighbour claims our temporary address */
        n[4] = 0x20; memcpy(n + 8, tp->addr.b, 16); n[24] = 2; n[25] = 1; memcpy(n + 26, PEER_MAC, 6);
        old = tp->addr;
        inject_icmp(&nic2, (const u8[6]){ 0x33, 0x33, 0, 0, 0, 1 }, &rtr, &ip6_all_nodes, n, 32, 255);
        ip6_ifaddr *tp2 = addr_with(&nic2, "2001:db8:1::", A6F_TEMPORARY, 0);
        CHECK(tp2 && !ip6_eq(&tp2->addr, &old) && tp2->dad_counter == 1, "DAD conflict (NA): temporary address replaced by a new random one");
        run(1500);
        CHECK(st2->state == A6_PREFERRED && tp2->state == A6_PREFERRED, "both preferred after DAD");
        ip6_src_for(&far, 0, &s);
        CHECK(ip6_eq(&s, &tp2->addr) || ip6_addr_if(&s) == &nic, "source selection prefers the temporary address (rule 7)");
        tp = tp2; st = st2;
    }
    {
        send_ra(&nic2, "2001:db8:1::", 0, 100, 60, 0);          /* short lifetimes */
        CHECK(st->valid_until == host_now + 7200000ull && st->pref_until == host_now + 60000 && tp->pref_until <= host_now + 60000,
              "RFC 4862 two-hour rule: valid 100 s -> 2 hours; preferred 60 s for stable and temporary");
        send_ra(&nic2, "2001:db8:1::", 0, 0xFFFFFFFF, 0xFFFFFFFF, 0);   /* infinite again; the temporary keeps its own limit */
        ip6_ifaddr *old = tp;
        CHECK(st->pref_until == IP6_FOREVER && tp->pref_until == host_now + 60000, "infinite prefix: temporary address keeps its shorter lifetime");
        run(56000);
        ip6_ifaddr *fresh = NULL;
        for (int k = 0; k < IP6_ADDRS; k++)
            if (&nic2.ip6.addr[k] != old && (nic2.ip6.addr[k].flags & A6F_TEMPORARY) && nic2.ip6.addr[k].state != A6_FREE &&
                nic2.ip6.addr[k].state != A6_DUPLICATE) fresh = &nic2.ip6.addr[k];
        CHECK(old->regen_done && fresh, "RFC 8981: a new temporary address REGEN_ADVANCE before the old one is deprecated");
        run(5000);
        CHECK(old->state == A6_DEPRECATED, "the old temporary address deprecated at its preferred lifetime");
    }
    {
        ip6_iid_mode = 0;                                        /* a duplicate EUI-64 link-local address: IPv6 off */
        net_add_if(&nic3);
        ip6_addr ll3 = A("fe80::5054:ff:fe00:3");
        u8 n[32] = { 136, 0 };
        n[4] = 0x20; memcpy(n + 8, ll3.b, 16); n[24] = 2; n[25] = 1; memcpy(n + 26, PEER_MAC, 6);
        inject_icmp(&nic3, (const u8[6]){ 0x33, 0x33, 0, 0, 0, 1 }, &rtr, &ip6_all_nodes, n, 32, 255);
        mark = nsent;
        run(5000);
        CHECK(nic3.ip6.disabled && find(mark, &nic3, IP6_ICMP, 133) < 0, "duplicate EUI-64 link-local: IPv6 switched off on that interface (no RS)");
    }

    /* ---- DHCPv6: messages ------------------------------------------------------------------------------------------- */
    {
        u8 duid[20], m[300];
        int n = dhcp6_duid(nic.mac, 1, 0x2A2B2C2D, duid);
        CHECK(hexeq(duid, n, G_DUID_LLT), "DUID-LLT golden bytes");
        n = dhcp6_duid(nic.mac, 0, 0, duid);
        int len = dhcp6_build(m, DHCP6_SOLICIT, 0x123456, duid, n, 100, NULL, 0x00123456);
        CHECK(hexeq(m, len, G_SOLICIT), "DHCPv6 Solicit golden bytes (DUID-LL, elapsed time, IA_NA, ORO 23/24)");
        len = dhcp6_build(m, DHCP6_INFO_REQUEST, 0xABCDEF, duid, n, 0, NULL, 0);
        CHECK(hexeq(m, len, G_INFO_REQ), "DHCPv6 Information-request golden bytes");
        dhcp6_msg srv;
        memset(&srv, 0, sizeof srv);
        put16(srv.server_id, 3); put16(srv.server_id + 2, 1); memcpy(srv.server_id + 4, PEER_MAC, 6); srv.server_id_len = 10;
        srv.addr = A("2001:db8:1::d:1"); srv.has_addr = 1;
        len = dhcp6_build(m, DHCP6_REQUEST, 0x123457, duid, n, 0, &srv, 0x00123456);
        CHECK(hexeq(m, len, G_REQUEST), "DHCPv6 Request golden bytes (server id, IA_NA with the address)");
    }
    /* ---- DHCPv6: stateful (M flag) end to end on eth1 --------------------------------------------------------- */
    {
        mark = nsent;
        send_ra(&nic2, "2001:db8:1::", 0x80, 86400, 14400, 0);
        run(1500);
        i = find(mark, &nic2, IP_UDP, -1);
        u8 *p = i >= 0 ? payload(i) : NULL;
        dhcp6_msg msg;
        int ok3 = p && get16(p + 2) == 547 && sent[i % RING][14 + 7] == 1 && !dhcp6_parse(p + 8, get16(p + 4) - 8, &msg) &&
                  msg.type == DHCP6_SOLICIT && msg.has_ia && msg.has_client_id;
        CHECK(ok3, "M flag: Solicit to ff02::1:2 port 547, hop limit 1, with IA_NA");
        u32 xid = ok3 ? msg.xid : 0;
        dhcp_reply(&nic2, DHCP6_ADVERTISE, xid, "2001:db8:1::d:1", 3600, 7200);
        mark = nsent;
        run(2500);
        i = find(mark, &nic2, IP_UDP, -1);
        p = i >= 0 ? payload(i) : NULL;
        ok3 = p && !dhcp6_parse(p + 8, get16(p + 4) - 8, &msg) && msg.type == DHCP6_REQUEST && msg.server_id_len == 10 && msg.has_addr;
        CHECK(ok3, "Advertise -> Request with the server id and the offered address");
        dhcp_reply(&nic2, DHCP6_REPLY, ok3 ? msg.xid : 0, "2001:db8:1::d:1", 3600, 7200);
        run(20);                                                  /* the client reads its socket in the tick */
        ip6_addr da = A("2001:db8:1::d:1");
        ip6_ifaddr *dh = ip6_find_addr(&nic2, &da);
        int dns_ok = 0;
        ip6_addr d5 = A("2001:db8::5353");
        for (int k = 0; k < IP6_DNS; k++) if (nic2.ip6.rdnss[k].until > host_now && ip6_eq(&nic2.ip6.rdnss[k].addr, &d5)) dns_ok = 1;
        CHECK(dh && (dh->flags & A6F_DHCP) && dh->plen == 128 && dh->state == A6_TENTATIVE && dns_ok, "Reply: the address (/128, DAD first) and its DNS server");
        run(1500);
        CHECK(dh && dh->state == A6_PREFERRED && !strcmp(dhcp6_state_name(&nic2), "bound"), "DHCPv6 address preferred, client bound");
        mark = nsent;
        run(1800 * 1000 + 100);
        i = find(mark, &nic2, IP_UDP, -1);
        p = i >= 0 ? payload(i) : NULL;
        CHECK(p && !dhcp6_parse(p + 8, get16(p + 4) - 8, &msg) && msg.type == DHCP6_RENEW && msg.server_id_len == 10, "T1 (1800 s): Renew to the same server");
    }
    /* ---- DHCPv6: stateless (O flag) on lo-less eth0 --------------------------------------------------------------- */
    {
        mark = nsent;
        send_ra(&nic, "2001:db8:1::", 0x40, 7200, 3600, 0);
        run(1500);
        i = find(mark, &nic, IP_UDP, -1);
        u8 *p = i >= 0 ? payload(i) : NULL;
        dhcp6_msg msg;
        int ok4 = p && !dhcp6_parse(p + 8, get16(p + 4) - 8, &msg) && msg.type == DHCP6_INFO_REQUEST && !msg.has_ia;
        CHECK(ok4, "O flag: Information-request (no IA)");
        dhcp_reply(&nic, DHCP6_REPLY, ok4 ? msg.xid : 0, NULL, 0, 0);
        run(20);
        ip6_addr d5 = A("2001:db8::5353");
        int dns_ok = 0;
        for (int k = 0; k < IP6_DNS; k++) if (nic.ip6.rdnss[k].until > host_now && ip6_eq(&nic.ip6.rdnss[k].addr, &d5)) dns_ok = 1;
        CHECK(dns_ok && !strcmp(dhcp6_state_name(&nic), "informed"), "Reply: DNS server from DHCPv6");
    }

    printf("%s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
    return failures != 0;
}
