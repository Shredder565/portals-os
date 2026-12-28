/*
 * iphlpapi.c - iphlpapi.dll: the network adapters (see ../iphlp_abi.h).
 *   GetAdaptersInfo (IP_ADAPTER_INFO: name, description, MAC, IPv4 address,
 *   mask, gateway, DHCP), GetNetworkParams (host name, DNS server),
 *   GetNumberOfInterfaces, GetBestInterface, IpRenewAddress / IpReleaseAddress
 *   (renew: DHCP starts again on the interface), GetIfTable-less helpers of
 *   ours: PortalsNetworkUp (1 when an interface other than loopback has an
 *   address) for the shell's tray icon.
 */
#include "../../../src/user/user.h"
#include "../iphlp_abi.h"

typedef unsigned int DWORD;
typedef int BOOL;
USER_SYSCALL(NtIphlp, 0x1E10);
_Static_assert(IPHLP_SYS == 0x1E10, "iphlp system call number");

typedef struct ip_addr_string { struct ip_addr_string *Next; char IpAddress[16]; char IpMask[16]; DWORD Context; } IP_ADDR_STRING_;
typedef struct ip_adapter_info {
    struct ip_adapter_info *Next; DWORD ComboIndex; char AdapterName[260]; char Description[132]; DWORD AddressLength; u8 Address[8];
    DWORD Index, Type, DhcpEnabled; IP_ADDR_STRING_ *CurrentIpAddress; IP_ADDR_STRING_ IpAddressList, GatewayList, DhcpServer;
    BOOL HaveWins; IP_ADDR_STRING_ PrimaryWinsServer, SecondaryWinsServer; sptr LeaseObtained, LeaseExpires;              /* time_t */
} IP_ADAPTER_INFO_;

static void ip_str(u32 ip, char *out) { fmt_snprintf(out, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); }
static int list(iphlp_if *ifs) { long long n = (long long)KCALL(NtIphlp, KA(IPH_LIST), KA(ifs), 16); return n < 0 ? 0 : n > 16 ? 16 : (int)n; }

static DWORD WINAPI GetAdaptersInfo(IP_ADAPTER_INFO_ *out, DWORD *size)
{
    iphlp_if ifs[16];
    int n = list(ifs), k = 0;
    if (!size) return 87;
    for (int i = 0; i < n; i++) if (!(ifs[i].flags & 2)) k++;
    DWORD need = (DWORD)k * sizeof *out;
    if (!k) { *size = 0; return 232; }                    /* ERROR_NO_DATA */
    if (!out || *size < need) { *size = need; return 111; }   /* ERROR_BUFFER_OVERFLOW */
    *size = need;
    memset(out, 0, need);
    k = 0;
    for (int i = 0; i < n; i++) {
        if (ifs[i].flags & 2) continue;
        IP_ADAPTER_INFO_ *a = &out[k];
        if (k) out[k - 1].Next = a;
        fmt_snprintf(a->AdapterName, sizeof a->AdapterName, "{PORTALS-%s}", ifs[i].name);
        fmt_snprintf(a->Description, sizeof a->Description, "%s (%s)", ifs[i].driver[0] ? ifs[i].driver : "network adapter", ifs[i].name);
        a->AddressLength = 6; memcpy(a->Address, ifs[i].mac, 6);
        a->Index = ifs[i].ifindex; a->ComboIndex = ifs[i].ifindex; a->Type = 6;      /* MIB_IF_TYPE_ETHERNET */
        a->DhcpEnabled = (ifs[i].flags & 4) != 0;
        ip_str(ifs[i].ip, a->IpAddressList.IpAddress); ip_str(ifs[i].mask, a->IpAddressList.IpMask);
        ip_str(ifs[i].gw, a->GatewayList.IpAddress); ip_str(0xFFFFFFFF, a->GatewayList.IpMask);
        ip_str(ifs[i].gw, a->DhcpServer.IpAddress);
        a->CurrentIpAddress = &a->IpAddressList;
        k++;
    }
    return 0;
}
typedef struct { char HostName[132]; char DomainName[132]; IP_ADDR_STRING_ *CurrentDnsServer; IP_ADDR_STRING_ DnsServerList; DWORD NodeType;
                 char ScopeId[260]; DWORD EnableRouting, EnableProxy, EnableDns; } FIXED_INFO_;
typedef BOOL (WINAPI *gcn_fn)(char *, DWORD *);
static DWORD WINAPI GetNetworkParams(FIXED_INFO_ *out, DWORD *size)
{
    if (!size) return 87;
    if (!out || *size < sizeof *out) { *size = sizeof *out; return 111; }
    memset(out, 0, sizeof *out);
    DWORD n = sizeof out->HostName;
    gcn_fn g = (gcn_fn)find_export(find_dll("kernel32.dll"), "GetComputerNameA");
    if (!g || !g(out->HostName, &n)) strcpy(out->HostName, "portals");
    iphlp_if ifs[16];
    int c = list(ifs);
    for (int i = 0; i < c; i++) if (!(ifs[i].flags & 2) && ifs[i].dns) { ip_str(ifs[i].dns, out->DnsServerList.IpAddress); break; }
    out->CurrentDnsServer = &out->DnsServerList;
    out->NodeType = 8; out->EnableDns = 1;
    return 0;
}
static DWORD WINAPI GetNumberOfInterfaces(DWORD *n) { iphlp_if ifs[16]; if (!n) return 87; *n = (DWORD)list(ifs); return 0; }
static DWORD WINAPI GetBestInterface(DWORD dest, DWORD *idx)
{
    (void)dest;
    iphlp_if ifs[16];
    int n = list(ifs);
    for (int i = 0; i < n; i++) if (!(ifs[i].flags & 2) && ifs[i].ip) { if (idx) *idx = ifs[i].ifindex; return 0; }
    return 1231;                                           /* ERROR_NETWORK_UNREACHABLE */
}
typedef struct { DWORD Index; wchar Name[128]; } IP_ADAPTER_INDEX_MAP_;
static DWORD WINAPI IpRenewAddress(const IP_ADAPTER_INDEX_MAP_ *a) { return KCALL(NtIphlp, KA(IPH_RENEW), KA((a ? a->Index : 0)), 0) ? 0 : 2; }
static DWORD WINAPI IpReleaseAddress(const IP_ADAPTER_INDEX_MAP_ *a) { (void)a; return 50; }
/* private: the interfaces as the kernel lists them, and "is the network up" for the tray */
static int WINAPI PortalsNetworkList(iphlp_if *out, int max) { long long n = (long long)KCALL(NtIphlp, KA(IPH_LIST), KA(out), KA((max < 0 ? 0 : max))); return n < 0 ? 0 : (int)n; }
static int WINAPI PortalsNetworkRenew(DWORD ifindex) { return (int)KCALL(NtIphlp, KA(IPH_RENEW), KA(ifindex), 0); }
static int WINAPI PortalsNetworkUp(void)
{
    iphlp_if ifs[16];
    int n = list(ifs);
    for (int i = 0; i < n; i++) if (!(ifs[i].flags & 2) && (ifs[i].flags & 1) && ifs[i].ip) return 1;
    return 0;
}

#define E(n) { #n, (void *)n }
static const export_t iphlpapi_exports[] = {
    E(GetAdaptersInfo), E(GetBestInterface), E(GetNetworkParams), E(GetNumberOfInterfaces), E(IpReleaseAddress), E(IpRenewAddress),
    E(PortalsNetworkList), E(PortalsNetworkRenew), E(PortalsNetworkUp), { NULL, NULL }
};
USER_DLL(iphlpapi, "iphlpapi.dll", iphlpapi_exports);
