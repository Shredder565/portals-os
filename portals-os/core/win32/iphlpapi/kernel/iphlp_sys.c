/*
 * iphlp_sys.c - the network interfaces for user mode (iphlpapi.dll, Settings >
 * Network): a list with addresses, and "renew the DHCP lease". The interface
 * list is the stack's own (core/net/net.h, compiled in by drivers/net/netstack.c).
 */
#include "../../../src/kapi.h"
#include "../../../net/net.h"
#include "../iphlp_abi.h"

void dhcp_start(netif *nif);
int  dhcp_bound(netif *nif);

static u64 k_iphlp(u64 op, u64 a, u64 b)
{
    if (op == IPH_LIST) {
        iphlp_if tmp[16];
        int n = 0;
        memset(tmp, 0, sizeof tmp);
        for (netif *nif = net_ifs; nif && n < 16; nif = nif->next, n++) {
            iphlp_if *o = &tmp[n];
            strncpy(o->name, nif->name, sizeof o->name - 1);
            if (nif->driver) strncpy(o->driver, nif->driver, sizeof o->driver - 1);
            memcpy(o->mac, nif->mac, 6);
            o->mtu = nif->mtu; o->ip = nif->ip; o->mask = nif->mask; o->gw = nif->gw; o->dns = nif->dns;
            o->flags = ((nif->flags & NETIF_UP) ? 1 : 0) | ((nif->flags & NETIF_NOARP) ? 2 : 0) | (nif->dhcp ? 4 : 0);
            o->ifindex = (u32)nif->ifindex;
            o->rx_packets = nif->rx_packets; o->tx_packets = nif->tx_packets;
        }
        if (b > (u64)n) b = (u64)n;
        if (b && copy_to_user((void *)a, tmp, (size_t)b * sizeof tmp[0]) < 0) return ~0ull;
        return (u64)n;
    }
    if (op == IPH_RENEW) {
        int n = 0;
        for (netif *nif = net_ifs; nif; nif = nif->next)
            if (nif->dhcp && (!a || (u32)nif->ifindex == (u32)a)) { dhcp_start(nif); n++; }
        klog("net", "DHCP: lease renewal asked for on %d interface%s (process %u)\n", n, n == 1 ? "" : "s", current_pid());
        return (u64)n;
    }
    return ~0ull;
}

static int iphlp_init(void) { ksyscall_register(IPHLP_SYS, (ksyscall_fn)(void *)k_iphlp); return 0; }
static driver_t iphlp_driver = { "iphlp", iphlp_init, NULL };
KAPI_DRIVER(iphlp_driver);
