/*
 * wlantest.c - wlanapi.dll from a Windows program's point of view (loaded
 * with LoadLibrary, like programs that work with or without Wi-Fi do):
 *   wlantest                     interfaces, state, the visible networks, saved profiles
 *   wlantest wait <seconds>      wait until the interface is connected
 *   wlantest connect <ssid> [passphrase]   connect with a temporary profile (XML), wait, report
 *   wlantest profile <ssid> <passphrase>   WlanSetProfile, WlanGetProfile (the key must come back protected),
 *                                          WlanConnect by profile name with notifications, WlanDisconnect,
 *                                          WlanDeleteProfile
 * Prints RESULT lines for tests/net/wifi/run.sh.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef struct { ULONG uSSIDLength; UCHAR ucSSID[32]; } SSID;
typedef struct { GUID InterfaceGuid; WCHAR strInterfaceDescription[256]; DWORD isState; } IFINFO;
typedef struct { DWORD dwNumberOfItems, dwIndex; IFINFO InterfaceInfo[1]; } IFLIST;
typedef struct {
    WCHAR strProfileName[256]; SSID dot11Ssid; DWORD dot11BssType, uNumberOfBssids; BOOL bNetworkConnectable; DWORD wlanNotConnectableReason;
    DWORD uNumberOfPhyTypes, dot11PhyTypes[8]; BOOL bMorePhyTypes; DWORD wlanSignalQuality; BOOL bSecurityEnabled; DWORD auth, cipher, dwFlags, dwReserved;
} NET;
typedef struct { DWORD dwNumberOfItems, dwIndex; NET Network[1]; } NETLIST;
typedef struct { DWORD wlanConnectionMode; LPCWSTR strProfile; SSID *pDot11Ssid; void *pDesiredBssidList; DWORD dot11BssType, dwFlags; } CONNPARAMS;
typedef struct { DWORD isState, mode; WCHAR strProfileName[256]; struct { SSID ssid; DWORD bsstype; UCHAR bssid[6], pad[2]; DWORD phy, phyidx, quality, rx, tx; } a; struct { BOOL sec, onex; DWORD auth, cipher; } s; } CONNATTR;
typedef struct { WCHAR strProfileName[256]; DWORD dwFlags; } PROF;
typedef struct { DWORD dwNumberOfItems, dwIndex; PROF ProfileInfo[1]; } PROFLIST;

static DWORD (WINAPI *pOpen)(DWORD, void *, DWORD *, HANDLE *);
static DWORD (WINAPI *pClose)(HANDLE, void *);
static DWORD (WINAPI *pEnum)(HANDLE, void *, IFLIST **);
static DWORD (WINAPI *pScan)(HANDLE, const GUID *, const SSID *, const void *, void *);
static DWORD (WINAPI *pList)(HANDLE, const GUID *, DWORD, void *, NETLIST **);
static DWORD (WINAPI *pConnect)(HANDLE, const GUID *, const CONNPARAMS *, void *);
static DWORD (WINAPI *pQuery)(HANDLE, const GUID *, DWORD, void *, DWORD *, void **, DWORD *);
static DWORD (WINAPI *pProfiles)(HANDLE, const GUID *, void *, PROFLIST **);
static void (WINAPI *pFree)(void *);
static DWORD (WINAPI *pSetProfile)(HANDLE, const GUID *, DWORD, LPCWSTR, LPCWSTR, BOOL, void *, DWORD *);
static DWORD (WINAPI *pGetProfile)(HANDLE, const GUID *, LPCWSTR, void *, LPWSTR *, DWORD *, DWORD *);
static DWORD (WINAPI *pDeleteProfile)(HANDLE, const GUID *, LPCWSTR, void *);
static DWORD (WINAPI *pDisconnect)(HANDLE, const GUID *, void *);
typedef struct { DWORD NotificationSource, NotificationCode; GUID InterfaceGuid; DWORD dwDataSize; void *pData; } NOTIF;
static DWORD (WINAPI *pRegister)(HANDLE, DWORD, BOOL, void (WINAPI *)(NOTIF *, void *), void *, void *, DWORD *);
static volatile LONG seen[32];
static void WINAPI on_notify(NOTIF *n, void *ctx)
{
    if (ctx == (void *)0x1234 && n->NotificationSource == 8 && n->NotificationCode < 32) InterlockedIncrement(&seen[n->NotificationCode]);
}

static int wait_connected(HANDLE h, const GUID *g, int seconds, CONNATTR *out)
{
    for (int i = 0; i < seconds * 10; i++) {
        DWORD size, *st = NULL;
        if (pQuery(h, g, 6, NULL, &size, (void **)&st, NULL) == 0 && st) {
            DWORD s = *st;
            pFree(st);
            if (s == 1) {
                CONNATTR *a = NULL;
                if (pQuery(h, g, 7, NULL, &size, (void **)&a, NULL) == 0 && a) { *out = *a; pFree(a); return 1; }
            }
        }
        Sleep(100);
    }
    return 0;
}

int main(int argc, char **argv)
{
    HMODULE m = LoadLibraryA("wlanapi.dll");
    if (!m) { printf("RESULT wlantest FAIL no wlanapi.dll\n"); return 1; }
#define GET(v, n) v = (void *)GetProcAddress(m, n); if (!v) { printf("RESULT wlantest FAIL no %s\n", n); return 1; }
    GET(pOpen, "WlanOpenHandle") GET(pClose, "WlanCloseHandle") GET(pEnum, "WlanEnumInterfaces") GET(pScan, "WlanScan")
    GET(pList, "WlanGetAvailableNetworkList") GET(pConnect, "WlanConnect") GET(pQuery, "WlanQueryInterface") GET(pProfiles, "WlanGetProfileList") GET(pFree, "WlanFreeMemory")
    HANDLE h; DWORD ver; IFLIST *ifs = NULL;
    if (pOpen(2, NULL, &ver, &h) != 0 || pEnum(h, NULL, &ifs) != 0 || !ifs) { printf("RESULT wlantest FAIL open/enum\n"); return 1; }
    if (!ifs->dwNumberOfItems) { printf("RESULT wlantest OK interfaces=0\n"); pFree(ifs); pClose(h, NULL); return 0; }
    GUID g = ifs->InterfaceInfo[0].InterfaceGuid;
    printf("wlantest: interface \"%ls\" state %lu\n", ifs->InterfaceInfo[0].strInterfaceDescription, (unsigned long)ifs->InterfaceInfo[0].isState);
    pFree(ifs);
    CONNATTR ca;
    if (argc >= 3 && !strcmp(argv[1], "wait")) {
        if (wait_connected(h, &g, atoi(argv[2]), &ca)) printf("RESULT wlanwait connected ssid=%.*s auth=%lu cipher=%lu signal=%lu\n", (int)ca.a.ssid.uSSIDLength, ca.a.ssid.ucSSID, (unsigned long)ca.s.auth, (unsigned long)ca.s.cipher, (unsigned long)ca.a.quality);
        else printf("RESULT wlanwait not connected\n");
        pClose(h, NULL);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "connect")) {
        WCHAR xml[1024];
        CONNPARAMS cp = { 1 /* temporary profile */, xml, NULL, NULL, 1, 0 };
        swprintf(xml, 1024, L"<?xml version=\"1.0\"?><WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\"><name>%hs</name>"
                 L"<SSIDConfig><SSID><name>%hs</name></SSID></SSIDConfig><connectionType>ESS</connectionType><MSM><security><authEncryption>"
                 L"<authentication>WPA2PSK</authentication><encryption>AES</encryption></authEncryption><sharedKey><keyType>passPhrase</keyType>"
                 L"<protected>false</protected><keyMaterial>%hs</keyMaterial></sharedKey></security></MSM></WLANProfile>", argv[2], argv[2], argc > 3 ? argv[3] : "");
        DWORD r = pConnect(h, &g, &cp, NULL);
        if (r) { printf("RESULT wlanconnect FAIL error %lu\n", (unsigned long)r); return 1; }
        int ok = wait_connected(h, &g, 20, &ca);
        if (ok) Sleep(2500);                              /* give DHCP a moment before the script goes on */
        if (ok) printf("RESULT wlanconnect OK ssid=%.*s auth=%lu cipher=%lu\n", (int)ca.a.ssid.uSSIDLength, ca.a.ssid.ucSSID, (unsigned long)ca.s.auth, (unsigned long)ca.s.cipher);
        else printf("RESULT wlanconnect FAIL not connected after 20 s\n");
        pClose(h, NULL);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "profile")) {
        WCHAR xml[1024], name[64], *back = NULL;
        DWORD reason = 0, flags = 4 /* WLAN_PROFILE_GET_PLAINTEXT_KEY: must not be honoured */, r;
        GET(pSetProfile, "WlanSetProfile") GET(pGetProfile, "WlanGetProfile") GET(pDeleteProfile, "WlanDeleteProfile") GET(pDisconnect, "WlanDisconnect") GET(pRegister, "WlanRegisterNotification")
        swprintf(name, 64, L"%hs", argv[2]);
        swprintf(xml, 1024, L"<?xml version=\"1.0\"?><WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\"><name>%hs</name>"
                 L"<SSIDConfig><SSID><name>%hs</name></SSID></SSIDConfig><connectionType>ESS</connectionType><connectionMode>manual</connectionMode><MSM><security><authEncryption>"
                 L"<authentication>WPA2PSK</authentication><encryption>AES</encryption></authEncryption><sharedKey><keyType>passPhrase</keyType>"
                 L"<protected>false</protected><keyMaterial>%hs</keyMaterial></sharedKey></security></MSM></WLANProfile>", argv[2], argv[2], argv[3]);
        pDisconnect(h, &g, NULL); Sleep(500);
        pDeleteProfile(h, &g, name, NULL);
        if ((r = pRegister(h, 8, TRUE, on_notify, (void *)0x1234, NULL, NULL)) != 0) { printf("RESULT wlanprofile FAIL WlanRegisterNotification %lu\n", (unsigned long)r); return 1; }
        if ((r = pSetProfile(h, &g, 0, xml, NULL, TRUE, NULL, &reason)) != 0) { printf("RESULT wlanprofile FAIL WlanSetProfile %lu reason %lx\n", (unsigned long)r, (unsigned long)reason); return 1; }
        int exists = pSetProfile(h, &g, 0, xml, NULL, FALSE, NULL, &reason) == ERROR_ALREADY_EXISTS;
        if ((r = pGetProfile(h, &g, name, NULL, &back, &flags, NULL)) != 0 || !back) { printf("RESULT wlanprofile FAIL WlanGetProfile %lu\n", (unsigned long)r); return 1; }
        WCHAR wpass[80];
        swprintf(wpass, 80, L"%hs", argv[3]);
        int prot = wcsstr(back, L"<protected>true</protected>") != NULL, leak = wcsstr(back, wpass) != NULL, manual = wcsstr(back, L"<connectionMode>manual</connectionMode>") != NULL;
        int named = wcsstr(back, name) != NULL && wcsstr(back, L"<authentication>WPA2PSK</authentication>") != NULL && wcsstr(back, L"<keyMaterial>") != NULL;
        printf("wlantest: WlanGetProfile gave %d characters of XML, flags %lu\n", (int)wcslen(back), (unsigned long)flags);
        pFree(back);
        CONNPARAMS cp = { 0 /* a saved profile */, name, NULL, NULL, 1, 0 };
        if ((r = pConnect(h, &g, &cp, NULL)) != 0) { printf("RESULT wlanprofile FAIL WlanConnect %lu\n", (unsigned long)r); return 1; }
        int ok = wait_connected(h, &g, 20, &ca);
        Sleep(600);
        pScan(h, &g, NULL, NULL, NULL); Sleep(1500);
        pDisconnect(h, &g, NULL); Sleep(1000);
        r = pDeleteProfile(h, &g, name, NULL);
        DWORD gone = pGetProfile(h, &g, name, NULL, &back, NULL, NULL);
        pRegister(h, 0, TRUE, NULL, NULL, NULL, NULL);
        printf("RESULT wlanprofile %s set=1 exists=%d protected=%d leaked=%d manual=%d xml=%d connected=%d deleted=%d notif_start=%d notif_complete=%d notif_scan=%d notif_disconnected=%d\n",
               ok && exists && prot && !leak && manual && named && !flags && r == 0 && gone == ERROR_NOT_FOUND && seen[9] && seen[10] && seen[7] && seen[21] ? "OK" : "FAIL",
               exists, prot, leak, manual, named, ok, r == 0 && gone == ERROR_NOT_FOUND, seen[9] > 0, seen[10] > 0, seen[7] > 0, seen[21] > 0);
        pClose(h, NULL);
        return 0;
    }
    NETLIST *nl = NULL;
    pScan(h, &g, NULL, NULL, NULL);
    Sleep(1500);
    int n = 0, connected = 0, secure = 0, saved = 0;
    if (pList(h, &g, 0, NULL, &nl) == 0 && nl) {
        n = (int)nl->dwNumberOfItems;
        for (int i = 0; i < n; i++) {
            NET *w = &nl->Network[i];
            printf("wlantest: network \"%.*s\" signal %lu%% auth %lu cipher %lu%s%s%s\n", (int)w->dot11Ssid.uSSIDLength, w->dot11Ssid.ucSSID, (unsigned long)w->wlanSignalQuality,
                   (unsigned long)w->auth, (unsigned long)w->cipher, w->dwFlags & 1 ? " [connected]" : "", w->dwFlags & 2 ? " [profile]" : "", w->bNetworkConnectable ? "" : " [not connectable]");
            connected += w->dwFlags & 1; secure += w->bSecurityEnabled != 0; saved += (w->dwFlags & 2) != 0;
        }
        pFree(nl);
    }
    PROFLIST *pl = NULL;
    int profiles = 0;
    if (pProfiles(h, &g, NULL, &pl) == 0 && pl) { profiles = (int)pl->dwNumberOfItems; pFree(pl); }
    printf("RESULT wlantest OK interfaces=1 networks=%d secure=%d connected=%d profiles=%d\n", n, secure, connected, profiles);
    pClose(h, NULL);
    return 0;
}
