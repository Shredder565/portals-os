/*
 * wlanapi.c - wlanapi.dll, the Windows "Native Wifi" API (user mode, inside
 * portals.dll), on the kernel's Wi-Fi service (core/drivers/net/wifi,
 * system calls 0x1D40.., wlan_abi.h).
 *
 * There: WlanOpenHandle / WlanCloseHandle, WlanEnumInterfaces, WlanScan,
 * WlanGetAvailableNetworkList, WlanGetNetworkBssList (one entry per network),
 * WlanConnect (saved profile by name, temporary profile XML, or the SSID of
 * an open / saved network), WlanDisconnect, WlanQueryInterface (interface
 * state, current connection, RSSI, channel, auto-config), WlanGetProfileList,
 * WlanSetProfile (the profile XML's SSID, passphrase and connectionMode are
 * saved in the registry by the kernel), WlanGetProfile (the profile as XML;
 * the key comes back <protected>true</protected>: the machine-key-encrypted
 * value as hex, never the passphrase - also when the caller asks for
 * WLAN_PROFILE_GET_PLAINTEXT_KEY, as Windows does for callers without the
 * right), WlanDeleteProfile, WlanRegisterNotification (ACM notifications:
 * scan complete, connection start / complete / attempt fail, disconnected,
 * from a small polling thread), WlanFreeMemory, WlanReasonCodeToString.
 * Not there: profiles with <protected>true</protected> keys given TO
 * WlanSetProfile, 802.1X profiles, ad-hoc, hosted networks, MSM notifications.
 * The stored key is only obfuscated (see wifi_kernel.c) until DPAPI exists.
 */
#include "../../../src/user/user.h"
#include "../../../drivers/net/wifi/wlan_abi.h"

typedef u32 DWORD; typedef int BOOL; typedef khandle HANDLE;
typedef struct { u32 a; u16 b, c; u8 d[8]; } GUID;
USER_SYSCALL(NtWlanStatus, 0x1D40);
USER_SYSCALL(NtWlanScan, 0x1D41);
USER_SYSCALL(NtWlanList, 0x1D42);
USER_SYSCALL(NtWlanConnect, 0x1D43);
USER_SYSCALL(NtWlanDisconnect, 0x1D44);
USER_SYSCALL(NtWlanProfiles, 0x1D45);
USER_SYSCALL(NtWlanForget, 0x1D46);
USER_SYSCALL(NtWlanSetProfile, 0x1D47);
USER_SYSCALL(NtWlanGetProfile, 0x1D48);

#define ERROR_SUCCESS 0
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_NOT_SUPPORTED 50
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NOT_FOUND 1168
#define ERROR_INVALID_STATE 5023

typedef struct { u32 uSSIDLength; u8 ucSSID[32]; } DOT11_SSID;
typedef struct { GUID InterfaceGuid; wchar strInterfaceDescription[256]; u32 isState; } WLAN_INTERFACE_INFO;
typedef struct { DWORD dwNumberOfItems, dwIndex; WLAN_INTERFACE_INFO InterfaceInfo[1]; } WLAN_INTERFACE_INFO_LIST;
typedef struct {
    wchar strProfileName[256]; DOT11_SSID dot11Ssid; u32 dot11BssType, uNumberOfBssids; BOOL bNetworkConnectable; u32 wlanNotConnectableReason;
    u32 uNumberOfPhyTypes, dot11PhyTypes[8]; BOOL bMorePhyTypes; u32 wlanSignalQuality; BOOL bSecurityEnabled;
    u32 dot11DefaultAuthAlgorithm, dot11DefaultCipherAlgorithm; DWORD dwFlags, dwReserved;
} WLAN_AVAILABLE_NETWORK;
typedef struct { DWORD dwNumberOfItems, dwIndex; WLAN_AVAILABLE_NETWORK Network[1]; } WLAN_AVAILABLE_NETWORK_LIST;
typedef struct { u32 wlanConnectionMode; const wchar *strProfile; DOT11_SSID *pDot11Ssid; void *pDesiredBssidList; u32 dot11BssType; DWORD dwFlags; } WLAN_CONNECTION_PARAMETERS;
typedef struct {
    u32 isState, wlanConnectionMode; wchar strProfileName[256];
    struct { DOT11_SSID dot11Ssid; u32 dot11BssType; u8 dot11Bssid[6]; u8 pad[2]; u32 dot11PhyType, uDot11PhyIndex, wlanSignalQuality, ulRxRate, ulTxRate; } assoc;
    struct { BOOL bSecurityEnabled, bOneXEnabled; u32 dot11AuthAlgorithm, dot11CipherAlgorithm; } sec;
} WLAN_CONNECTION_ATTRIBUTES;
typedef struct { wchar strProfileName[256]; DWORD dwFlags; } WLAN_PROFILE_INFO;
typedef struct { DWORD dwNumberOfItems, dwIndex; WLAN_PROFILE_INFO ProfileInfo[1]; } WLAN_PROFILE_INFO_LIST;
typedef struct {
    DOT11_SSID dot11Ssid; u32 uPhyId; u8 dot11Bssid[6]; u8 pad[2]; u32 dot11BssType, dot11BssPhyType; int lRssi; u32 uLinkQuality; u8 bInRegDomain; u8 pad2;
    u16 usBeaconPeriod; u64 ullTimestamp, ullHostTimestamp; u16 usCapabilityInformation; u8 pad3[2]; u32 ulChCenterFrequency;
    struct { u32 uRateSetLength; u16 usRateSet[126]; } wlanRateSet; u32 ulIeOffset, ulIeSize;
} WLAN_BSS_ENTRY;
typedef struct { DWORD dwTotalSize, dwNumberOfItems; WLAN_BSS_ENTRY wlanBssEntries[1]; } WLAN_BSS_LIST;

static u32 open_handles;
static void notify_stop(void);

static void *zalloc(size_t n) { void *p = proc_alloc(n); if (p) memset(p, 0, n); return p; }
static int handle_ok(HANDLE h) { return ((uptr)h & 0xFFFF0000) == 0x574C0000 && open_handles; }
static void guid_for(const wlan_status *s, GUID *g)
{
    g->a = 0x504F5254; g->b = 0x414C; g->c = 0x5357;           /* "PORTALSW" + the MAC address */
    g->d[0] = 0x4C; g->d[1] = 0x4E; memcpy(g->d + 2, s->mac, 6);
}
static u32 win_state(const wlan_status *s)
{
    switch (s->state) {
    case 6: return 1;                                            /* connected */
    case 1: return 6;                                            /* discovering */
    case 2: case 4: return 5;                                    /* associating */
    case 3: case 5: return 7;                                    /* authenticating */
    default: return 4;                                           /* disconnected */
    }
}
static void ssid_to_w(const u8 *ssid, int len, wchar *out)      /* UTF-8 -> UTF-16 (plain bytes above ASCII if malformed) */
{
    int n = 0;
    for (int i = 0; i < len && n < 255; ) {
        u32 c = ssid[i++];
        if (c >= 0xC0 && c < 0xE0 && i < len && (ssid[i] & 0xC0) == 0x80) c = (c & 0x1F) << 6 | (ssid[i++] & 0x3F);
        else if (c >= 0xE0 && c < 0xF0 && i + 1 < len && (ssid[i] & 0xC0) == 0x80 && (ssid[i + 1] & 0xC0) == 0x80) { c = (c & 0x0F) << 12 | (ssid[i] & 0x3F) << 6 | (ssid[i + 1] & 0x3F); i += 2; }
        out[n++] = (wchar)c;
    }
    out[n] = 0;
}
static int w_to_utf8(const wchar *w, int wn, u8 *out, int max)
{
    int n = 0;
    for (int i = 0; i < wn && w[i]; i++) {
        u32 c = w[i];
        if (c < 0x80) { if (n + 1 > max) break; out[n++] = (u8)c; }
        else if (c < 0x800) { if (n + 2 > max) break; out[n++] = (u8)(0xC0 | c >> 6); out[n++] = (u8)(0x80 | (c & 0x3F)); }
        else { if (n + 3 > max) break; out[n++] = (u8)(0xE0 | c >> 12); out[n++] = (u8)(0x80 | ((c >> 6) & 0x3F)); out[n++] = (u8)(0x80 | (c & 0x3F)); }
    }
    return n;
}
static void sec_to_win(int sec, int sae, u32 *auth, u32 *cipher)
{
    switch (sec) {
    case 0: *auth = 1; *cipher = 0; break;                       /* open */
    case 1: *auth = 1; *cipher = 0x101; break;                   /* WEP */
    case 2: *auth = 4; *cipher = 2; break;                       /* WPA-PSK, TKIP */
    case 3: *auth = sae ? 9 : 7; *cipher = 4; break;             /* RSNA-PSK (WPA3-SAE when that is what would be used), CCMP */
    case 4: *auth = 9; *cipher = 4; break;                       /* WPA3-SAE */
    case 5: *auth = 6; *cipher = 4; break;                       /* RSNA (802.1X) */
    case 6: *auth = 10; *cipher = 4; break;                      /* OWE */
    default: *auth = 1; *cipher = 0; break;
    }
}

static DWORD WINAPI WlanOpenHandle(DWORD version, void *reserved, DWORD *negotiated, HANDLE *h)
{
    if (!negotiated || !h || reserved || (version != 1 && version != 2)) return ERROR_INVALID_PARAMETER;
    *negotiated = version;
    open_handles++;
    *h = (HANDLE)(u64)(0x574C0000 | (open_handles & 0xFFFF));
    return ERROR_SUCCESS;
}
static DWORD WINAPI WlanCloseHandle(HANDLE h, void *reserved)
{
    (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (--open_handles == 0) notify_stop();                      /* the last handle: notifications end */
    return ERROR_SUCCESS;
}
static void WINAPI WlanFreeMemory(void *p) { if (p) proc_free(p); }

static DWORD WINAPI WlanEnumInterfaces(HANDLE h, void *reserved, WLAN_INTERFACE_INFO_LIST **out)
{
    wlan_status s;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!out || reserved) return ERROR_INVALID_PARAMETER;
    int present = (int)KCALL(NtWlanStatus, &s, sizeof s);
    WLAN_INTERFACE_INFO_LIST *l = zalloc(sizeof *l);
    if (!l) return ERROR_NOT_ENOUGH_MEMORY;
    if (present) {
        l->dwNumberOfItems = 1;
        guid_for(&s, &l->InterfaceInfo[0].InterfaceGuid);
        for (int i = 0; i < 255 && s.adapter[i]; i++) l->InterfaceInfo[0].strInterfaceDescription[i] = (u8)s.adapter[i];
        l->InterfaceInfo[0].isState = present == 1 ? win_state(&s) : 0;      /* 0: not ready (still starting) */
    }
    *out = l;
    return ERROR_SUCCESS;
}

static int have_interface(wlan_status *s) { return (int)KCALL(NtWlanStatus, s, sizeof *s) == 1; }

static DWORD WINAPI WlanScan(HANDLE h, const GUID *g, const DOT11_SSID *ssid, const void *ie, void *reserved)
{
    wlan_status s;
    (void)ssid; (void)ie; (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g) return ERROR_INVALID_PARAMETER;
    if (!have_interface(&s)) return ERROR_NOT_FOUND;
    return (DWORD)KCALL(NtWlanScan);
}

static DWORD WINAPI WlanGetAvailableNetworkList(HANDLE h, const GUID *g, DWORD flags, void *reserved, WLAN_AVAILABLE_NETWORK_LIST **out)
{
    wlan_status s;
    (void)flags;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !out || reserved) return ERROR_INVALID_PARAMETER;
    if (!have_interface(&s)) return ERROR_NOT_FOUND;
    wlan_network *nets = zalloc(sizeof(wlan_network) * 64);
    if (!nets) return ERROR_NOT_ENOUGH_MEMORY;
    int n = (int)KCALL(NtWlanList, nets, 64);
    WLAN_AVAILABLE_NETWORK_LIST *l = zalloc(sizeof *l + sizeof(WLAN_AVAILABLE_NETWORK) * (size_t)(n ? n - 1 : 0));
    if (!l) { proc_free(nets); return ERROR_NOT_ENOUGH_MEMORY; }
    l->dwNumberOfItems = (DWORD)n;
    for (int i = 0; i < n; i++) {
        WLAN_AVAILABLE_NETWORK *w = &l->Network[i];
        wlan_network *k = &nets[i];
        if (k->flags & WLAN_NET_HAS_PROFILE) ssid_to_w(k->ssid, k->ssid_len, w->strProfileName);
        w->dot11Ssid.uSSIDLength = k->ssid_len; memcpy(w->dot11Ssid.ucSSID, k->ssid, k->ssid_len);
        w->dot11BssType = 1;                                     /* infrastructure */
        w->uNumberOfBssids = k->bss_count;
        w->bNetworkConnectable = (k->flags & WLAN_NET_CONNECTABLE) != 0;
        w->wlanNotConnectableReason = w->bNetworkConnectable ? 0 : 0x00080002;   /* WLAN_REASON_CODE_NETWORK_NOT_COMPATIBLE-like */
        w->uNumberOfPhyTypes = 1;
        w->dot11PhyTypes[0] = k->he ? 10 : k->vht ? 8 : k->ht ? 7 : k->band ? 4 : 6;
        w->wlanSignalQuality = k->signal;
        w->bSecurityEnabled = k->security != 0;
        sec_to_win(k->security, 0, &w->dot11DefaultAuthAlgorithm, &w->dot11DefaultCipherAlgorithm);
        w->dwFlags = (k->flags & WLAN_NET_CONNECTED ? 1 : 0) | (k->flags & WLAN_NET_HAS_PROFILE ? 2 : 0);
    }
    proc_free(nets);
    *out = l;
    return ERROR_SUCCESS;
}

static DWORD WINAPI WlanGetNetworkBssList(HANDLE h, const GUID *g, const DOT11_SSID *ssid, u32 bss_type, BOOL security, void *reserved, WLAN_BSS_LIST **out)
{
    wlan_status s;
    (void)bss_type; (void)security;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !out || reserved) return ERROR_INVALID_PARAMETER;
    if (!have_interface(&s)) return ERROR_NOT_FOUND;
    wlan_network *nets = zalloc(sizeof(wlan_network) * 64);
    if (!nets) return ERROR_NOT_ENOUGH_MEMORY;
    int n = (int)KCALL(NtWlanList, nets, 64), m = 0;
    size_t size = sizeof(WLAN_BSS_LIST) + sizeof(WLAN_BSS_ENTRY) * (size_t)(n ? n - 1 : 0);
    WLAN_BSS_LIST *l = zalloc(size);
    if (!l) { proc_free(nets); return ERROR_NOT_ENOUGH_MEMORY; }
    for (int i = 0; i < n; i++) {
        wlan_network *k = &nets[i];
        if (ssid && (ssid->uSSIDLength != k->ssid_len || memcmp(ssid->ucSSID, k->ssid, k->ssid_len))) continue;
        WLAN_BSS_ENTRY *e = &l->wlanBssEntries[m++];
        e->dot11Ssid.uSSIDLength = k->ssid_len; memcpy(e->dot11Ssid.ucSSID, k->ssid, k->ssid_len);
        memcpy(e->dot11Bssid, k->bssid, 6);
        e->dot11BssType = 1; e->dot11BssPhyType = k->he ? 10 : k->vht ? 8 : k->ht ? 7 : k->band ? 4 : 6;
        e->lRssi = k->rssi; e->uLinkQuality = k->signal; e->bInRegDomain = 1; e->usBeaconPeriod = 100;
        e->usCapabilityInformation = (u16)(1 | (k->security ? 0x10 : 0));
        e->ulChCenterFrequency = (u32)(k->band ? 5000 + 5 * k->channel : k->channel == 14 ? 2484 : 2407 + 5 * k->channel) * 1000;
    }
    l->dwNumberOfItems = (DWORD)m; l->dwTotalSize = (DWORD)size;
    proc_free(nets);
    *out = l;
    return ERROR_SUCCESS;
}

/* the text between <tag> and </tag> of a profile XML (first occurrence after `from`) */
static int xml_text(const wchar *xml, const char *tag, const wchar *from, u8 *out, int max, const wchar **end)
{
    size_t tl = strlen(tag);
    for (const wchar *p = from ? from : xml; *p; p++) {
        if (*p != '<') continue;
        size_t i = 0;
        while (i < tl && p[1 + i] == (wchar)tag[i]) i++;
        if (i != tl || p[1 + tl] != '>') continue;
        const wchar *s = p + 2 + tl, *e = s;
        while (*e && *e != '<') e++;
        if (end) *end = e;
        return w_to_utf8(s, (int)(e - s), out, max);
    }
    return -1;
}

/* What we need from a profile XML: <SSIDConfig><SSID><name>NAME</name>, <keyMaterial>PASSPHRASE</keyMaterial>
 * (with <protected>false</protected>), <connectionMode>auto|manual</connectionMode>. 1 ok, 0 bad profile,
 * -1 a protected key (we cannot take those back yet). */
static int parse_profile(const wchar *xml, u8 *ssid, int *ssid_len, char *key, int *auto_connect)
{
    u8 t[16];
    const wchar *cfg = xml;
    for (const wchar *p = xml; *p; p++) if (p[0] == '<' && p[1] == 'S' && p[2] == 'S' && p[3] == 'I' && p[4] == 'D' && p[5] == '>') { cfg = p; break; }
    int nl = xml_text(xml, "name", cfg, ssid, 32, NULL);
    if (nl <= 0) return 0;
    *ssid_len = nl;
    int kl = xml_text(xml, "keyMaterial", NULL, (u8 *)key, 79, NULL);
    if (kl < 0) kl = 0;
    key[kl] = 0;
    int pl = xml_text(xml, "protected", NULL, t, 15, NULL);
    if (kl && pl == 4 && !memcmp(t, "true", 4)) return -1;
    int ml = xml_text(xml, "connectionMode", NULL, t, 15, NULL);
    *auto_connect = !(ml == 6 && !memcmp(t, "manual", 6));
    return 1;
}

static DWORD WINAPI WlanSetProfile(HANDLE h, const GUID *g, DWORD flags, const wchar *xml, const wchar *security, BOOL overwrite, void *reserved, DWORD *reason)
{
    u8 ssid[33];
    char key[80];
    wlan_profile_data old;
    int len = 0, ac = 1;
    (void)flags; (void)security; (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !xml) return ERROR_INVALID_PARAMETER;
    if (reason) *reason = 0;
    int r = parse_profile(xml, ssid, &len, key, &ac);
    if (r <= 0) { if (reason) *reason = r < 0 ? 0x00080009 : 0x00080003; return 1206; }   /* ERROR_BAD_PROFILE */
    if (!overwrite && KCALL(NtWlanGetProfile, ssid, KA(len), &old, sizeof old) == 0) return 183;   /* ERROR_ALREADY_EXISTS */
    DWORD e = (DWORD)KCALL(NtWlanSetProfile, ssid, KA(len), key[0] ? key : NULL, KA(ac));
    memset(key, 0, sizeof key);
    if (e == 86 && reason) *reason = 0x00080013;                 /* a bad key */
    return e == 86 ? 1206 : e;
}

static const wchar *xml_put(wchar *o, const wchar *end, const char *t)
{
    while (*t && o < end) *o++ = (u8)*t++;
    return o;
}
static DWORD WINAPI WlanGetProfile(HANDLE h, const GUID *g, const wchar *name, void *reserved, wchar **xml, DWORD *flags, DWORD *access)
{
    static const char hx[] = "0123456789ABCDEF";
    u8 ssid[33];
    wlan_profile_data d;
    char t[300];
    (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !name || !xml) return ERROR_INVALID_PARAMETER;
    int len = w_to_utf8(name, 256, ssid, 32);
    if (KCALL(NtWlanGetProfile, ssid, KA(len), &d, sizeof d) != 0) return ERROR_NOT_FOUND;
    wchar *out = zalloc(2200 * sizeof(wchar)), *o = out;
    if (!out) return ERROR_NOT_ENOUGH_MEMORY;
    const wchar *end = out + 2190;
#define PUT(text) o = (wchar *)xml_put(o, end, text)
    PUT("<?xml version=\"1.0\"?>\r\n<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\r\n\t<name>");
    wchar wname[40];
    ssid_to_w(ssid, len, wname);
    for (int pass = 0; pass < 2; pass++) {                       /* the name twice: the profile's and the SSID's */
        for (const wchar *c = wname; *c && o < end - 6; c++) {
            if (*c == '&') PUT("&amp;"); else if (*c == '<') PUT("&lt;"); else if (*c == '>') PUT("&gt;"); else *o++ = *c;
        }
        if (!pass) {
            PUT("</name>\r\n\t<SSIDConfig>\r\n\t\t<SSID>\r\n\t\t\t<hex>");
            for (int i = 0; i < len; i++) { t[0] = hx[ssid[i] >> 4]; t[1] = hx[ssid[i] & 15]; t[2] = 0; PUT(t); }
            PUT("</hex>\r\n\t\t\t<name>");
        }
    }
    PUT("</name>\r\n\t\t</SSID>\r\n\t</SSIDConfig>\r\n\t<connectionType>ESS</connectionType>\r\n\t<connectionMode>");
    PUT(d.auto_connect ? "auto" : "manual");
    PUT("</connectionMode>\r\n\t<MSM>\r\n\t\t<security>\r\n\t\t\t<authEncryption>\r\n\t\t\t\t<authentication>");
    PUT(d.security == 0 ? "open" : d.security == 4 ? "WPA3SAE" : "WPA2PSK");
    PUT("</authentication>\r\n\t\t\t\t<encryption>");
    PUT(d.security == 0 ? "none" : "AES");
    PUT("</encryption>\r\n\t\t\t\t<useOneX>false</useOneX>\r\n\t\t\t</authEncryption>\r\n");
    if (d.key_len) {
        PUT("\t\t\t<sharedKey>\r\n\t\t\t\t<keyType>");
        PUT(d.key_kind == 1 ? "passPhrase" : "networkKey");
        PUT("</keyType>\r\n\t\t\t\t<protected>true</protected>\r\n\t\t\t\t<keyMaterial>");
        for (int i = 0; i < d.key_len; i++) { t[0] = hx[d.key[i] >> 4]; t[1] = hx[d.key[i] & 15]; t[2] = 0; PUT(t); }
        PUT("</keyMaterial>\r\n\t\t\t</sharedKey>\r\n");
    }
    PUT("\t\t</security>\r\n\t</MSM>\r\n</WLANProfile>\r\n");
#undef PUT
    *o = 0;
    *xml = out;
    if (flags) *flags = 0;                                       /* not WLAN_PROFILE_GET_PLAINTEXT_KEY: the key stays protected */
    if (access) *access = 0x000F0003;                            /* WLAN_ALL_ACCESS-ish: read, execute, write */
    return ERROR_SUCCESS;
}

static DWORD WINAPI WlanConnect(HANDLE h, const GUID *g, const WLAN_CONNECTION_PARAMETERS *p, void *reserved)
{
    wlan_status s;
    u8 ssid[33];
    char key[80];
    int len = 0, ac = 1;
    (void)reserved;
    key[0] = 0;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !p) return ERROR_INVALID_PARAMETER;
    if (!have_interface(&s)) return ERROR_NOT_FOUND;
    if (p->wlanConnectionMode == 1 && p->strProfile) {           /* temporary profile: the XML itself */
        if (parse_profile(p->strProfile, ssid, &len, key, &ac) <= 0) return 1206;
    } else if (p->wlanConnectionMode == 0 && p->strProfile) {    /* a saved profile by name (= the SSID) */
        wlan_profile_data d;
        len = w_to_utf8(p->strProfile, 256, ssid, 32);
        if (KCALL(NtWlanGetProfile, ssid, KA(len), &d, sizeof d) != 0) return ERROR_NOT_FOUND;
    } else if (p->pDot11Ssid && p->pDot11Ssid->uSSIDLength <= 32) {      /* discovery: an SSID (open network or saved key) */
        len = (int)p->pDot11Ssid->uSSIDLength; memcpy(ssid, p->pDot11Ssid->ucSSID, (size_t)len);
    } else return ERROR_INVALID_PARAMETER;
    if (p->pDot11Ssid && p->pDot11Ssid->uSSIDLength && p->pDot11Ssid->uSSIDLength <= 32 && p->wlanConnectionMode <= 1) {
        len = (int)p->pDot11Ssid->uSSIDLength; memcpy(ssid, p->pDot11Ssid->ucSSID, (size_t)len);
    }
    DWORD e = (DWORD)KCALL(NtWlanConnect, ssid, KA(len), key[0] ? key : NULL);
    memset(key, 0, sizeof key);
    return e;
}

static DWORD WINAPI WlanDisconnect(HANDLE h, const GUID *g, void *reserved)
{
    (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g) return ERROR_INVALID_PARAMETER;
    return (DWORD)KCALL(NtWlanDisconnect);
}

static DWORD WINAPI WlanQueryInterface(HANDLE h, const GUID *g, u32 opcode, void *reserved, DWORD *size, void **data, u32 *value_type)
{
    wlan_status s;
    (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !size || !data) return ERROR_INVALID_PARAMETER;
    if (!have_interface(&s)) return ERROR_NOT_FOUND;
    if (value_type) *value_type = 0;
    u32 v;
    switch (opcode) {
    case 1: case 2: v = 1; break;                                /* autoconf enabled, background scan enabled */
    case 6: v = win_state(&s); break;                            /* interface state */
    case 8: if (s.state != 6) return ERROR_INVALID_STATE; v = s.channel; break;
    case 0x10000102: if (s.state != 6) return ERROR_INVALID_STATE; v = (u32)s.rssi; break;
    case 7: {                                                    /* current connection */
        if (s.state < 2) return ERROR_INVALID_STATE;
        WLAN_CONNECTION_ATTRIBUTES *a = zalloc(sizeof *a);
        if (!a) return ERROR_NOT_ENOUGH_MEMORY;
        a->isState = win_state(&s);
        ssid_to_w(s.ssid, s.ssid_len, a->strProfileName);
        a->assoc.dot11Ssid.uSSIDLength = s.ssid_len; memcpy(a->assoc.dot11Ssid.ucSSID, s.ssid, s.ssid_len);
        a->assoc.dot11BssType = 1;
        memcpy(a->assoc.dot11Bssid, s.bssid, 6);
        a->assoc.dot11PhyType = 7;                               /* we associate as 802.11n */
        a->assoc.wlanSignalQuality = s.signal;
        a->assoc.ulRxRate = a->assoc.ulTxRate = 72200;           /* kbit/s: HT20 MCS7; the real rate lives in the firmware */
        a->sec.bSecurityEnabled = s.security != 0;
        sec_to_win(s.security, s.akm == 8, &a->sec.dot11AuthAlgorithm, &a->sec.dot11CipherAlgorithm);
        *data = a; *size = sizeof *a;
        return ERROR_SUCCESS;
    }
    default: return ERROR_NOT_SUPPORTED;
    }
    u32 *p = zalloc(4);
    if (!p) return ERROR_NOT_ENOUGH_MEMORY;
    *p = v; *data = p; *size = 4;
    return ERROR_SUCCESS;
}

static DWORD WINAPI WlanGetProfileList(HANDLE h, const GUID *g, void *reserved, WLAN_PROFILE_INFO_LIST **out)
{
    wlan_profile pr[32];
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !out || reserved) return ERROR_INVALID_PARAMETER;
    int n = (int)KCALL(NtWlanProfiles, pr, 32);
    WLAN_PROFILE_INFO_LIST *l = zalloc(sizeof *l + sizeof(WLAN_PROFILE_INFO) * (size_t)(n ? n - 1 : 0));
    if (!l) return ERROR_NOT_ENOUGH_MEMORY;
    l->dwNumberOfItems = (DWORD)n;
    for (int i = 0; i < n; i++) ssid_to_w(pr[i].ssid, pr[i].ssid_len, l->ProfileInfo[i].strProfileName);
    *out = l;
    return ERROR_SUCCESS;
}

static DWORD WINAPI WlanDeleteProfile(HANDLE h, const GUID *g, const wchar *name, void *reserved)
{
    u8 ssid[33];
    (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (!g || !name) return ERROR_INVALID_PARAMETER;
    int len = w_to_utf8(name, 256, ssid, 32);
    return (DWORD)KCALL(NtWlanForget, ssid, KA(len));
}

/* ---- notifications ---------------------------------------------------------------------------
 * One thread per process (started by the first registration) looks at the interface four times
 * a second and tells the registered callback what changed, as WLAN_NOTIFICATION_SOURCE_ACM
 * notifications: scan_complete (7), connection_start (9), connection_complete (10),
 * connection_attempt_fail (11), disconnected (21). The callback runs on that thread, as on
 * Windows it runs on a thread of the API's. */
typedef struct { DWORD NotificationSource, NotificationCode; GUID InterfaceGuid; DWORD dwDataSize; void *pData; } WLAN_NOTIFICATION_DATA;
typedef struct { u32 wlanConnectionMode; wchar strProfileName[256]; DOT11_SSID dot11Ssid; u32 dot11BssType; BOOL bSecurityEnabled; DWORD wlanReasonCode, dwFlags; wchar strProfileXml[1]; } WLAN_CONNECTION_NOTIFICATION_DATA;
typedef void (WINAPI *wlan_cb)(WLAN_NOTIFICATION_DATA *, void *);
#define WLAN_NOTIFICATION_SOURCE_ACM 8
static struct { volatile wlan_cb cb; void *volatile ctx; volatile DWORD source; volatile int thread; } notif;

static void notify_stop(void) { notif.cb = NULL; notif.source = 0; }

static void notify(const wlan_status *s, DWORD code, int with_conn)
{
    wlan_cb cb = notif.cb;
    WLAN_NOTIFICATION_DATA d;
    static WLAN_CONNECTION_NOTIFICATION_DATA c;                  /* the notification thread only */
    if (!cb || !(notif.source & WLAN_NOTIFICATION_SOURCE_ACM)) return;
    memset(&d, 0, sizeof d);
    d.NotificationSource = WLAN_NOTIFICATION_SOURCE_ACM; d.NotificationCode = code;
    guid_for(s, &d.InterfaceGuid);
    if (with_conn) {
        memset(&c, 0, sizeof c);
        ssid_to_w(s->ssid, s->ssid_len, c.strProfileName);
        c.dot11Ssid.uSSIDLength = s->ssid_len; memcpy(c.dot11Ssid.ucSSID, s->ssid, s->ssid_len);
        c.dot11BssType = 1; c.bSecurityEnabled = s->security != 0;
        c.wlanReasonCode = code == 11 || code == 21 ? s->error : 0;   /* our WIFI_ERR_* numbers: WlanReasonCodeToString knows them */
        d.dwDataSize = sizeof c; d.pData = &c;
    }
    cb(&d, notif.ctx);
}

static DWORD WINAPI notify_thread(void *arg)
{
    typedef void (WINAPI *Sleep_t)(DWORD);
    Sleep_t sleep = (Sleep_t)find_export(find_dll("kernel32.dll"), "Sleep");
    wlan_status last, s;
    int have = 0;
    (void)arg;
    while (notif.cb && sleep) {
        if ((int)KCALL(NtWlanStatus, &s, sizeof s) == 1) {
            if (have) {
                if (s.scan_seq != last.scan_seq) notify(&s, 7, 0);
                if (last.state < 2 && s.state >= 2) notify(&s, 9, 1);
                if (last.state != 6 && s.state == 6) notify(&s, 10, 1);
                if (last.state == 6 && s.state != 6) notify(&last, 21, 1);
                if (last.state >= 2 && last.state < 6 && s.state < 2 && s.error) { wlan_status f = last; f.error = s.error; notify(&f, 11, 1); }
            }
            last = s; have = 1;
        }
        sleep(250);
    }
    notif.thread = 0;
    return 0;
}

static DWORD WINAPI WlanRegisterNotification(HANDLE h, DWORD source, BOOL ignore_dup, void *callback, void *ctx, void *reserved, DWORD *prev)
{
    typedef HANDLE (WINAPI *CreateThread_t)(void *, size_t, DWORD (WINAPI *)(void *), void *, DWORD, DWORD *);
    typedef BOOL (WINAPI *Close_t)(HANDLE);
    (void)ignore_dup; (void)reserved;
    if (!handle_ok(h)) return ERROR_INVALID_HANDLE;
    if (prev) *prev = notif.cb ? notif.source : 0;
    if (!source || !callback) { notif.cb = NULL; notif.source = 0; return ERROR_SUCCESS; }     /* WLAN_NOTIFICATION_SOURCE_NONE: unregister */
    notif.ctx = ctx; notif.source = source; notif.cb = (wlan_cb)callback;
    if (!notif.thread) {
        CreateThread_t ct = (CreateThread_t)find_export(find_dll("kernel32.dll"), "CreateThread");
        Close_t ch = (Close_t)find_export(find_dll("kernel32.dll"), "CloseHandle");
        notif.thread = 1;
        HANDLE t = ct ? ct(NULL, 0, notify_thread, NULL, 0, NULL) : NULL;
        if (!t) { notif.thread = 0; notif.cb = NULL; return ERROR_NOT_ENOUGH_MEMORY; }
        if (ch) ch(t);
    }
    return ERROR_SUCCESS;
}

static DWORD WINAPI WlanReasonCodeToString(DWORD reason, DWORD size, wchar *buf, void *reserved)
{
    static const char *names[] = { "The operation was successful.", "The network was not found.", "Authentication timed out.", "Authentication was rejected.",
        "Association timed out.", "Association was rejected.", "The key exchange timed out (wrong passphrase?).", "The access point disconnected.",
        "The connection was lost.", "The network's security type is not supported.", "The Wi-Fi driver reported an error.", "Disconnected by the user.", "The passphrase is wrong." };
    (void)reserved;
    if (!buf || !size) return ERROR_INVALID_PARAMETER;
    const char *t = reason < 13 ? names[reason] : "Unknown reason.";
    DWORD i = 0;
    for (; t[i] && i + 1 < size; i++) buf[i] = (u8)t[i];
    buf[i] = 0;
    return ERROR_SUCCESS;
}

#define E(n) { #n, (void *)n }
static const export_t wlanapi_exports[] = {
    E(WlanOpenHandle), E(WlanCloseHandle), E(WlanFreeMemory), E(WlanEnumInterfaces), E(WlanScan), E(WlanGetAvailableNetworkList),
    E(WlanGetNetworkBssList), E(WlanConnect), E(WlanDisconnect), E(WlanQueryInterface), E(WlanGetProfileList), E(WlanSetProfile),
    E(WlanGetProfile), E(WlanDeleteProfile), E(WlanRegisterNotification), E(WlanReasonCodeToString), { NULL, NULL }
};
USER_DLL(wlanapi, "wlanapi.dll", wlanapi_exports);
