/*
 * dhcp6.c - DHCPv6 client (RFC 8415), started by router advertisements:
 *
 *   O flag (and not M): stateless - Information-request, the Reply's DNS
 *   servers (option 23) and domain list (24) join the RDNSS/DNSSL lists;
 *   asked again after a day (IRT_DEFAULT).
 *   M flag: stateful - Solicit (collect Advertises for one RT, best
 *   preference wins; 255 at once) -> Request -> Reply with IA_NA: the
 *   address (a /128, DAD as for any other) with its lifetimes; Renew at
 *   T1, Rebind at T2, gone at the valid lifetime. A duplicate address is
 *   declined and we start over.
 *
 * Client identifier: DUID-LL from the MAC (stable; Portals Core has no
 * place to keep a DUID-LLT across boots yet), or DUID-LLT with
 * dhcp6_use_llt. IAID: the low 4 bytes of the MAC. Retransmission as in
 * RFC 8415 15 (RT doubles from IRT up to MRT, +-10% random).
 */
#include "net.h"

enum { S6_IDLE, S6_INFO, S6_INFO_DONE, S6_SOLICIT, S6_REQUEST, S6_BOUND, S6_RENEW, S6_REBIND };
static const char *const s6_names[] = { "idle", "information-request", "informed", "solicit", "request", "bound", "renew", "rebind" };

typedef struct dhcp6_state {
    int state, stateful, tries;
    u32 xid, iaid;
    u64 started, next_at, rt;
    u64 t1_at, t2_at, end_at, collect_until;
    dhcp6_msg server;                     /* the chosen server: id, offered / leased address */
    int have_adv;
    u8 duid[20]; int duid_len;
} dhcp6_state;

static udp_pcb *pcb;
int dhcp6_use_llt;
static const ip6_addr all_servers = { { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 2 } };

/* ---- message format ------------------------------------------------------------------- */
int dhcp6_duid(const u8 mac[6], int llt, u32 time2000, u8 *out)
{
    if (llt) { put16(out, 1); put16(out + 2, 1); put32(out + 4, time2000); memcpy(out + 8, mac, 6); return 14; }
    put16(out, 3); put16(out + 2, 1); memcpy(out + 4, mac, 6);
    return 10;
}

static u8 *opt(u8 *o, u16 code, const void *data, int len)
{
    put16(o, code); put16(o + 2, (u16)len);
    if (len) memcpy(o + 4, data, (size_t)len);
    return o + 4 + len;
}

int dhcp6_build(u8 *m, int type, u32 xid, const u8 *duid, int duid_len, u16 elapsed_cs, const dhcp6_msg *srv, u32 iaid)
{
    m[0] = (u8)type;
    m[1] = (u8)(xid >> 16); m[2] = (u8)(xid >> 8); m[3] = (u8)xid;
    u8 *o = opt(m + 4, 1, duid, duid_len);                                       /* client id */
    if (srv && srv->server_id_len && type != DHCP6_SOLICIT && type != DHCP6_REBIND && type != DHCP6_INFO_REQUEST)
        o = opt(o, 2, srv->server_id, srv->server_id_len);                        /* server id */
    u8 el[2];
    put16(el, elapsed_cs);
    o = opt(o, 8, el, 2);                                                         /* elapsed time */
    if (type != DHCP6_INFO_REQUEST) {                                             /* IA_NA */
        u8 ia[12 + 4 + 24];
        put32(ia, iaid); put32(ia + 4, 0); put32(ia + 8, 0);
        int ialen = 12;
        if (srv && srv->has_addr && type != DHCP6_SOLICIT) {                      /* IAADDR: the address we want */
            put16(ia + 12, 5); put16(ia + 14, 24);
            memcpy(ia + 16, srv->addr.b, 16);
            put32(ia + 32, 0); put32(ia + 36, 0);
            ialen += 28;
        }
        o = opt(o, 3, ia, ialen);
    }
    if (type != DHCP6_RELEASE && type != DHCP6_DECLINE) {
        static const u8 oro[4] = { 0, 23, 0, 24 };                                /* DNS servers, domain list */
        o = opt(o, 6, oro, 4);
    }
    return (int)(o - m);
}

static void parse_name_list(const u8 *v, int n, char *out, int max)
{
    int k = 0;
    for (int i = 0; i < n && v[i]; ) {                   /* the first name only */
        int l = v[i];
        if (i + 1 + l > n || k + l + 2 > max) break;
        if (k) out[k++] = '.';
        memcpy(out + k, v + i + 1, (size_t)l);
        k += l;
        i += 1 + l;
    }
    out[k] = 0;
}

int dhcp6_parse(const u8 *msg, int len, dhcp6_msg *m)
{
    memset(m, 0, sizeof *m);
    if (len < 4) return -1;
    m->type = msg[0];
    m->xid = (u32)msg[1] << 16 | (u32)msg[2] << 8 | msg[3];
    for (int i = 4; i < len; ) {
        if (i + 4 > len) return -1;
        int code = get16(msg + i), n = get16(msg + i + 2);
        const u8 *v = msg + i + 4;
        if (i + 4 + n > len) return -1;
        switch (code) {
        case 1: m->has_client_id = 1; break;
        case 2:
            if (n > (int)sizeof m->server_id) return -1;
            memcpy(m->server_id, v, (size_t)n);
            m->server_id_len = n;
            break;
        case 3:                                          /* IA_NA */
            if (n < 12) break;
            m->has_ia = 1;
            m->iaid = get32(v); m->t1 = get32(v + 4); m->t2 = get32(v + 8);
            for (int j = 12; j + 4 <= n; ) {
                int c = get16(v + j), l = get16(v + j + 2);
                if (j + 4 + l > n) break;
                const u8 *w = v + j + 4;
                if (c == 5 && l >= 24 && !m->has_addr) {
                    memcpy(m->addr.b, w, 16);
                    m->pref = get32(w + 16); m->valid = get32(w + 20);
                    m->has_addr = 1;
                    for (int k = 24; k + 4 <= l; ) {
                        int c2 = get16(w + k), l2 = get16(w + k + 2);
                        if (k + 4 + l2 > l) break;
                        if (c2 == 13 && l2 >= 2) m->addr_status = get16(w + k + 4);
                        k += 4 + l2;
                    }
                } else if (c == 13 && l >= 2) m->addr_status = get16(w);
                j += 4 + l;
            }
            break;
        case 7: if (n >= 1) m->preference = v[0]; break;
        case 13: if (n >= 2) m->status = get16(v); break;
        case 14: m->rapid_commit = 1; break;
        case 23:
            for (int j = 0; j + 16 <= n && m->ndns < IP6_DNS; j += 16) memcpy(m->dns[m->ndns++].b, v + j, 16);
            break;
        case 24: parse_name_list(v, n, m->domain, sizeof m->domain); break;
        }
        i += 4 + n;
    }
    return 0;
}

/* ---- the client ---------------------------------------------------------------------------- */
static void d6_send(netif *nif, int type)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    u8 m[300];
    u64 el = (ng_now_ms() - d->started) / 10;
    int len = dhcp6_build(m, type, d->xid, d->duid, d->duid_len, (u16)(el > 0xFFFF ? 0xFFFF : el),
                          (type == DHCP6_SOLICIT || type == DHCP6_INFO_REQUEST) ? NULL : &d->server, d->iaid);
    udp_sendto6(pcb, m, len, &all_servers, 547, (u32)nif->ifindex);
}

/* RFC 8415 15: RT = 2 RTprev + RAND * RTprev, RAND in [-0.1, 0.1], at most MRT */
static void backoff(dhcp6_state *d, u64 now, u64 irt, u64 mrt)
{
    if (!d->rt) d->rt = irt + irt * (ng_random() % 100) / 1000;                   /* first: RAND > 0 */
    else d->rt = 2 * d->rt + d->rt * (ng_random() % 200) / 1000 - d->rt / 10;
    if (mrt && d->rt > mrt) d->rt = mrt - mrt * (ng_random() % 100) / 1000;
    d->next_at = now + d->rt;
    d->tries++;
}

static void d6_begin(netif *nif, int state, u64 now, u64 delay)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    d->state = state;
    d->xid = ng_random() & 0xFFFFFF;
    d->tries = 0;
    d->rt = 0;
    d->started = now + delay;
    d->next_at = now + delay;
    d->have_adv = 0;
    if (state == S6_SOLICIT) memset(&d->server, 0, sizeof d->server);
}

void dhcp6_start(netif *nif, int stateful)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    if (d && d->state != S6_IDLE && (d->stateful || !stateful)) return;     /* already at it */
    if (!pcb) {
        pcb = udp_new();
        if (!pcb) return;
        pcb->fam = NET_FAM_V6;
        if (udp_bind6(pcb, NULL, 546) < 0) { udp_free(pcb); pcb = NULL; return; }
    }
    if (!d && !(d = nif->ip6.dhcp6 = kmalloc(sizeof *d))) return;
    memset(d, 0, sizeof *d);
    d->stateful = stateful;
    d->iaid = get32(nif->mac + 2);
    d->duid_len = dhcp6_duid(nif->mac, dhcp6_use_llt, ng_time2000(), d->duid);
    d6_begin(nif, stateful ? S6_SOLICIT : S6_INFO, ng_now_ms(), ng_random() % 1000);   /* SOL/INF_MAX_DELAY */
    kprintf("[net] %s: DHCPv6 %s\n", nif->name, stateful ? "(managed: address and DNS)" : "(other configuration: DNS)");
}

static void add_dns(netif *nif, const dhcp6_msg *m, u64 life_ms)
{
    ip6_if *v = &nif->ip6;
    u64 now = ng_now_ms();
    for (int i = 0; i < m->ndns; i++) {
        int k = -1;
        for (int j = 0; j < IP6_DNS; j++) if (v->rdnss[j].until > now && ip6_eq(&v->rdnss[j].addr, &m->dns[i])) k = j;
        if (k < 0) for (int j = 0; j < IP6_DNS && k < 0; j++) if (v->rdnss[j].until <= now) k = j;
        if (k < 0) break;
        v->rdnss[k].addr = m->dns[i];
        v->rdnss[k].until = now + life_ms;
    }
    if (m->domain[0]) {
        int k = -1;
        for (int j = 0; j < IP6_DNS; j++) if (v->dnssl[j].until > now && !ng_stricmp(v->dnssl[j].name, m->domain)) k = j;
        if (k < 0) for (int j = 0; j < IP6_DNS && k < 0; j++) if (v->dnssl[j].until <= now) k = j;
        if (k >= 0) { strcpy(v->dnssl[k].name, m->domain); v->dnssl[k].until = now + life_ms; }
    }
}

static void bound(netif *nif, const dhcp6_msg *m, u64 now)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    char a[IP6_STRLEN], b[IP6_STRLEN];
    u32 valid = m->valid, pref = m->pref, t1 = m->t1, t2 = m->t2;
    if (!t1 || !t2 || t1 > t2) { t1 = pref / 2; t2 = pref / 5 * 4; }                /* RFC 8415 21.4: our choice */
    if (!t1) { t1 = 1; t2 = 2; }
    u64 vms = valid == 0xFFFFFFFFu ? IP6_FOREVER : (u64)valid * 1000, pms = pref == 0xFFFFFFFFu ? IP6_FOREVER : (u64)pref * 1000;
    ip6_ifaddr *ia = ip6_find_addr(nif, &m->addr);
    int fresh = !ia;
    if (!ia) ia = ip6_add_addr(nif, &m->addr, 128, A6F_DHCP, vms, pms);
    else {
        ia->valid_until = vms == IP6_FOREVER ? IP6_FOREVER : now + vms;
        ia->pref_until = pms == IP6_FOREVER ? IP6_FOREVER : now + pms;
        if (ia->state == A6_DEPRECATED && pms) ia->state = A6_PREFERRED;
    }
    if (!ia) return;
    d->server.addr = m->addr;
    d->server.has_addr = 1;
    if (m->server_id_len) { memcpy(d->server.server_id, m->server_id, (size_t)m->server_id_len); d->server.server_id_len = m->server_id_len; }
    d->state = S6_BOUND;
    d->tries = 0;
    d->t1_at = now + t1 * 1000ull;
    d->t2_at = now + t2 * 1000ull;
    d->end_at = vms == IP6_FOREVER ? IP6_FOREVER : now + vms;
    d->next_at = d->t1_at;
    add_dns(nif, m, vms == IP6_FOREVER ? 86400000ull : vms);
    if (fresh)
        kprintf("[net] %s: DHCPv6 address %s, valid %u s, T1 %u s, DNS %s\n", nif->name, ip6_str(&m->addr, a), valid, t1,
                m->ndns ? ip6_str(&m->dns[0], b) : "-");
}

static void got_msg(netif *nif, const u8 *msg, int len, u64 now)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    dhcp6_msg m;
    if (dhcp6_parse(msg, len, &m) || m.xid != d->xid || !m.has_client_id) return;
    if (m.type == DHCP6_ADVERTISE && d->state == S6_SOLICIT) {
        if (!m.server_id_len || m.status || !m.has_ia || !m.has_addr || m.addr_status) return;
        if (!d->have_adv || m.preference > d->server.preference) { d->server = m; d->have_adv = 1; }
        if (m.preference == 255 || now >= d->collect_until) {
            d6_begin(nif, S6_REQUEST, now, 0);
        }
        return;
    }
    if (m.type != DHCP6_REPLY) return;
    if (d->state == S6_INFO) {
        char a[IP6_STRLEN];
        add_dns(nif, &m, 86400000ull);
        d->state = S6_INFO_DONE;
        d->next_at = now + 86400000ull;                  /* IRT_DEFAULT */
        kprintf("[net] %s: DHCPv6 information: DNS %s%s%s\n", nif->name, m.ndns ? ip6_str(&m.dns[0], a) : "-",
                m.domain[0] ? ", domain " : "", m.domain);
        return;
    }
    if (d->state == S6_REQUEST || d->state == S6_RENEW || d->state == S6_REBIND) {
        if (m.status == 2 || !m.has_addr || m.addr_status || !m.valid) {             /* NoAddrsAvail etc. */
            kprintf("[net] %s: DHCPv6 server has no address for us (status %d/%d)\n", nif->name, m.status, m.addr_status);
            if (d->state != S6_REQUEST) return;          /* keep the lease until it ends */
            d6_begin(nif, S6_SOLICIT, now, 5000);
            return;
        }
        bound(nif, &m, now);
    }
}

void dhcp6_addr_failed(netif *nif, const ip6_addr *a)
{
    dhcp6_state *d = nif->ip6.dhcp6;
    if (!d || !d->server.has_addr || !ip6_eq(&d->server.addr, a)) return;
    u64 now = ng_now_ms();
    d->xid = ng_random() & 0xFFFFFF;
    d->started = now;
    d6_send(nif, DHCP6_DECLINE);                        /* once; then a fresh start */
    d6_begin(nif, S6_SOLICIT, now, 1000);
}

void dhcp6_tick(u64 now)
{
    if (!pcb) return;
    u8 m[1500];
    int len;
    ip6_addr src;
    u32 scope;
    while ((len = udp_recvfrom6(pcb, m, sizeof m, &src, NULL, &scope)) >= 0) {
        netif *n = net_if_by_index(scope);
        if (n && n->ip6.dhcp6) got_msg(n, m, len, now);
    }
    for (netif *n = net_ifs; n; n = n->next) {
        dhcp6_state *d = n->ip6.dhcp6;
        if (!d || d->state == S6_IDLE || now < d->next_at) continue;
        if (!ip6_linklocal(n, NULL)) { d->next_at = now + 500; continue; }   /* DHCPv6 needs our fe80:: address */
        switch (d->state) {
        case S6_INFO:
            d6_send(n, DHCP6_INFO_REQUEST);
            backoff(d, now, 1000, 3600000);
            break;
        case S6_INFO_DONE:
            d6_begin(n, S6_INFO, now, 0);
            break;
        case S6_SOLICIT:
            if (d->have_adv) { d6_begin(n, S6_REQUEST, now, 0); break; }
            d6_send(n, DHCP6_SOLICIT);
            backoff(d, now, 1000, 3600000);
            if (d->tries == 1) d->collect_until = d->next_at;
            break;
        case S6_REQUEST:
            if (d->tries >= 10) { d6_begin(n, S6_SOLICIT, now, 0); break; }   /* REQ_MAX_RC */
            d6_send(n, DHCP6_REQUEST);
            backoff(d, now, 1000, 30000);
            break;
        case S6_BOUND:
            d->state = S6_RENEW;
            d->xid = ng_random() & 0xFFFFFF;
            d->started = now;
            d->rt = 0;
            /* fall through */
        case S6_RENEW:
        case S6_REBIND:
            if (now >= d->end_at) {
                char a[IP6_STRLEN];
                kprintf("[net] %s: DHCPv6 lease of %s ended\n", n->name, ip6_str(&d->server.addr, a));
                ip6_ifaddr *ia = ip6_find_addr(n, &d->server.addr);
                if (ia) ip6_del_addr(n, ia);
                d6_begin(n, S6_SOLICIT, now, 0);
                break;
            }
            if (d->state == S6_RENEW && now >= d->t2_at) {
                d->state = S6_REBIND;
                d->xid = ng_random() & 0xFFFFFF;
                d->rt = 0;
            }
            d6_send(n, d->state == S6_RENEW ? DHCP6_RENEW : DHCP6_REBIND);
            backoff(d, now, 10000, 600000);
            if (d->state == S6_RENEW && d->next_at > d->t2_at) d->next_at = d->t2_at;
            if (d->end_at != IP6_FOREVER && d->next_at > d->end_at) d->next_at = d->end_at;
            break;
        }
    }
}

const char *dhcp6_state_name(netif *nif)
{
    return nif->ip6.dhcp6 ? s6_names[nif->ip6.dhcp6->state] : NULL;
}
