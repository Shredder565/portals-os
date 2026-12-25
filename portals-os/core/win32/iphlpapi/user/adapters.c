/*
 * adapters.c - iphlpapi.dll: GetAdaptersAddresses and the interface names and
 * numbers around it (the rest: iphlpapi.c). IPv4 addresses; change notices
 * are accepted but never come (NotifyIpInterfaceChange).
 */
#include "../../../src/user/user.h"
#include "../iphlp_abi.h"
typedef u32 DWORD;
USER_SYSCALL(ipa_sys, 0x1E10);
static int list(iphlp_if *ifs) { s64 n = (s64)ipa_sys((u64)IPH_LIST, (u64)ifs, 16); return n < 0 ? 0 : n > 16 ? 16 : (int)n; }
static u8 *put_sa(u8 *d, u32 ip) { memset(d, 0, 16); d[0] = 2; u32 b = __builtin_bswap32(ip); memcpy(d + 4, &b, 4); return d + 16; }
static wchar *put_name(u8 **p, const char *s) { wchar *w = (wchar *)*p; size_t i = 0; do w[i] = (u8)s[i]; while (s[i++]); *p += (i * 2 + 7) & ~7ull; return w; }
#define U32(p, o) (*(u32 *)((p) + (o)))
#define U64(p, o) (*(u64 *)((p) + (o)))
static DWORD WINAPI GetAdaptersAddresses(DWORD fam, DWORD fl, void *res, u8 *out, DWORD *size)
{
    (void)res;
    iphlp_if ifs[16];
    int n = list(ifs);
    if (!size || (fam && fam != 2 && fam != 23)) return 87;
    DWORD need = (DWORD)n * (448 + 64 + 32 + 32 + 48 + 64 + 256 + 128);
    if (!n) return 232;
    if (!out || *size < need) { *size = need; return 111; }
    memset(out, 0, need);
    u8 *prev = NULL, *p = out;
    for (int i = 0; i < n; i++) {
        u8 *a = p;
        int lo = (ifs[i].flags & 2) != 0;
        char t[140];
        p += 448;
        if (prev) U64(prev, 8) = (u64)a;
        prev = a;
        U32(a, 0) = 448; U32(a, 4) = ifs[i].ifindex; U32(a, 108) = ifs[i].ifindex;
        fmt_snprintf(t, sizeof t, "{PORTALS-%s}", ifs[i].name);
        strcpy((char *)p, t); U64(a, 16) = (u64)p; p += (strlen(t) + 8) & ~7ull;
        U64(a, 56) = (u64)put_name(&p, "");
        fmt_snprintf(t, sizeof t, "%s (%s)", ifs[i].driver[0] ? ifs[i].driver : "network adapter", ifs[i].name);
        U64(a, 64) = (u64)put_name(&p, t);
        U64(a, 72) = (u64)put_name(&p, lo ? "Loopback Pseudo-Interface 1" : ifs[i].name);
        if (!lo) { memcpy(a + 80, ifs[i].mac, 6); U32(a, 88) = 6; }
        U32(a, 92) = 0x80 | (ifs[i].flags & 4 ? 4 : 0);    /* IPv4 enabled, DHCP */
        U32(a, 96) = lo ? 0xFFFFFFFF : 1500;
        U32(a, 100) = lo ? 24 : 6;
        U32(a, 104) = lo || (ifs[i].flags & 1) ? 1 : 2;    /* IfOperStatusUp, Down */
        U64(a, 184) = U64(a, 192) = 1000000000ull;
        U32(a, 216) = 25; U32(a, 220) = 25;
        U64(a, 224) = (u64)(lo ? 24 : 6) << 48 | (u64)ifs[i].ifindex << 24;
        U32(a, 248) = 1;
        if (fam != 23 && ifs[i].ip && !(fl & 1)) {
            u8 *u = p; p += 64;
            U64(a, 24) = (u64)u;
            U32(u, 0) = 64; U64(u, 16) = (u64)p; U32(u, 24) = 16; p = put_sa(p, ifs[i].ip);
            U32(u, 32) = lo ? 2 : 3; U32(u, 36) = lo ? 2 : 3; U32(u, 40) = 4;      /* preferred */
            U32(u, 44) = U32(u, 48) = U32(u, 52) = 0xFFFFFFFF;
            for (u32 m = ifs[i].mask; m; m <<= 1) u[56]++;
        }
        if (fam != 23 && ifs[i].dns && !(fl & 8)) { u8 *u = p; p += 32; U64(a, 48) = (u64)u; U32(u, 0) = 32; U64(u, 16) = (u64)p; U32(u, 24) = 16; p = put_sa(p, ifs[i].dns); }
        if (fam != 23 && ifs[i].gw && (fl & 0x80)) { u8 *u = p; p += 32; U64(a, 208) = (u64)u; U32(u, 0) = 32; U64(u, 16) = (u64)p; U32(u, 24) = 16; p = put_sa(p, ifs[i].gw); }
    }
    *size = need;
    return 0;
}
static DWORD WINAPI if_nametoindex(const char *s) { iphlp_if ifs[16]; int n = list(ifs); for (int i = 0; s && i < n; i++) if (!strcmp(ifs[i].name, s)) return ifs[i].ifindex; return 0; }
static char *WINAPI if_indextoname(DWORD x, char *o) { iphlp_if ifs[16]; int n = list(ifs); for (int i = 0; o && i < n; i++) if (ifs[i].ifindex == x) return strcpy(o, ifs[i].name); return NULL; }
static DWORD WINAPI ConvertInterfaceIndexToLuid(DWORD x, u64 *l) { iphlp_if ifs[16]; int n = list(ifs); for (int i = 0; l && i < n; i++) if (ifs[i].ifindex == x) { *l = (u64)(ifs[i].flags & 2 ? 24 : 6) << 48 | (u64)x << 24; return 0; } return 2; }
static DWORD WINAPI ConvertInterfaceLuidToIndex(const u64 *l, DWORD *x) { if (!l || !x) return 87; *x = (DWORD)(*l >> 24) & 0xFFFFFF; return 0; }
static DWORD WINAPI ConvertInterfaceLuidToNameW(const u64 *l, wchar *o, u64 n) { char b[64]; if (!l || !o || !if_indextoname((DWORD)(*l >> 24) & 0xFFFFFF, b)) return 87; size_t k = strlen(b); if (k >= n) return 8; for (size_t i = 0; i <= k; i++) o[i] = (u8)b[i]; return 0; }
static DWORD WINAPI NotifyIpInterfaceChange(u32 fam, void *cb, void *ctx, u8 first, void **h) { (void)fam; (void)cb; (void)ctx; (void)first; if (h) *h = (void *)1; return 0; }
static DWORD WINAPI CancelMibChangeNotify2(void *h) { (void)h; return 0; }
static DWORD WINAPI GetBestRoute2(void) { return 50; }

/* MIB_IF_ROW2 (1352 bytes): what programs list interfaces with (Python's socket.if_nameindex) */
#define ROW2 1352
static void put_row2(u8 *r, const iphlp_if *f)
{
    int lo = (f->flags & 2) != 0, up = lo || (f->flags & 1);
    wchar *alias = (wchar *)(r + 28), *desc = (wchar *)(r + 542);
    char t[140];
    memset(r, 0, ROW2);
    U64(r, 0) = (u64)(lo ? 24 : 6) << 48 | (u64)f->ifindex << 24;                  /* InterfaceLuid */
    U32(r, 8) = f->ifindex;
    U32(r, 12) = 0x504F5254; U32(r, 24) = f->ifindex;                              /* InterfaceGuid: made from the index */
    for (int i = 0; f->name[i] && i < 256; i++) alias[i] = (u8)f->name[i];
    fmt_snprintf(t, sizeof t, "%s (%s)", f->driver[0] ? f->driver : "network adapter", f->name);
    for (int i = 0; t[i]; i++) desc[i] = (u8)t[i];
    if (!lo) { U32(r, 1056) = 6; memcpy(r + 1060, f->mac, 6); memcpy(r + 1092, f->mac, 6); }
    U32(r, 1124) = lo ? 0xFFFFFFFF : 1500;
    U32(r, 1128) = lo ? 24 : 6;                                                    /* Type */
    U32(r, 1140) = lo ? 0 : 14;                                                    /* PhysicalMediumType: 802.3 */
    U32(r, 1144) = lo ? 1 : 2;                                                     /* AccessType: loopback, broadcast */
    U32(r, 1148) = 1;
    r[1152] = lo ? 0 : 3;                                                          /* HardwareInterface, FilterInterface.. */
    U32(r, 1156) = up ? 1 : 2;                                                     /* OperStatus */
    U32(r, 1160) = 1;                                                              /* AdminStatus */
    U32(r, 1164) = up ? 1 : 2;                                                     /* MediaConnectState */
    U32(r, 1184) = 1;
    U64(r, 1192) = U64(r, 1200) = 1000000000ull;                                   /* link speeds */
}
static DWORD WINAPI GetIfTable2Ex(int level, void **out)
{
    iphlp_if ifs[16];
    int n = list(ifs);
    (void)level;
    if (!out) return 87;
    u8 *t = proc_alloc(8 + ROW2 * (size_t)n);
    if (!t) return 8;
    U64(t, 0) = (u64)n;
    for (int i = 0; i < n; i++) put_row2(t + 8 + ROW2 * i, &ifs[i]);
    *out = t;
    return 0;
}
static DWORD WINAPI GetIfTable2(void **out) { return GetIfTable2Ex(0, out); }
static void WINAPI FreeMibTable(void *t) { proc_free(t); }
static DWORD WINAPI GetIfEntry2(u8 *row)
{
    iphlp_if ifs[16];
    int n = list(ifs);
    if (!row) return 87;
    DWORD x = U32(row, 8) ? U32(row, 8) : (DWORD)(U64(row, 0) >> 24) & 0xFFFFFF;
    for (int i = 0; i < n; i++) if (ifs[i].ifindex == x) { put_row2(row, &ifs[i]); return 0; }
    return 2;
}

#define E(f) { #f, (void *)f }
static const export_t adapters[] = {
    E(GetAdaptersAddresses), E(if_nametoindex), E(if_indextoname), E(ConvertInterfaceIndexToLuid), E(ConvertInterfaceLuidToIndex), E(ConvertInterfaceLuidToNameW),
    E(NotifyIpInterfaceChange), { "NotifyUnicastIpAddressChange", (void *)NotifyIpInterfaceChange }, { "NotifyRouteChange2", (void *)NotifyIpInterfaceChange },
    E(CancelMibChangeNotify2), E(GetBestRoute2), E(GetIfTable2), E(GetIfTable2Ex), E(GetIfEntry2), E(FreeMibTable), { NULL, NULL }
};
USER_DLL(adapters, "iphlpapi.dll", adapters);
