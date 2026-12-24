/* iphlp_abi.h - network adapters for user mode: system call IPHLP_SYS (op, a, b).
 * Kernel: kernel/iphlp_sys.c (reads the stack's interface list, core/net/net.h);
 * user: user/iphlpapi.c (iphlpapi.dll: GetAdaptersInfo, GetNetworkParams, IpRenewAddress...). */
#ifndef PORTALS_IPHLP_ABI_H
#define PORTALS_IPHLP_ABI_H
#define IPHLP_SYS 0x1E10
enum { IPH_LIST,            /* (iphlp_if *out, max) -> number of interfaces (loopback included) */
       IPH_RENEW };         /* (ifindex or 0 = every DHCP interface) -> number of interfaces whose lease is asked for again */
typedef struct {
    char name[8], driver[24];
    unsigned char mac[6];
    unsigned short mtu;
    unsigned int ip, mask, gw, dns;      /* host byte order; 0 = not configured */
    unsigned int flags;                  /* bit 0 up, bit 1 loopback, bit 2 address from DHCP */
    unsigned int ifindex, lease_s;
    unsigned int rx_packets, tx_packets;
    unsigned char ip6[16];               /* the link-local IPv6 address (zero = none) */
} iphlp_if;
#endif
