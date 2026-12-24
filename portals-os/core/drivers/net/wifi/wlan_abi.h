/*
 * wlan_abi.h - what user mode (wlanapi.dll in portals.dll, the shell's tray)
 * and the kernel's Wi-Fi service (wifi_kernel.c) say to each other.
 * System calls 0x1D40..0x1D4F. Plain structures, no pointers inside.
 */
#ifndef PORTALS_WLAN_ABI_H
#define PORTALS_WLAN_ABI_H

#define WLAN_SYS_STATUS     0x1D40    /* (wlan_status *out, size)                  -> 1 if there is an adapter, 0 if none */
#define WLAN_SYS_SCAN       0x1D41    /* ()                                         -> 0, or a Win32 error */
#define WLAN_SYS_LIST       0x1D42    /* (wlan_network *out, max)                   -> number of networks */
#define WLAN_SYS_CONNECT    0x1D43    /* (const u8 *ssid, len, const char *passphrase or NULL: saved profile / open) -> 0 or error */
#define WLAN_SYS_DISCONNECT 0x1D44    /* ()                                         */
#define WLAN_SYS_PROFILES   0x1D45    /* (wlan_profile *out, max)                   -> number of saved networks */
#define WLAN_SYS_FORGET     0x1D46    /* (const u8 *ssid, len)                      -> 0 or 1168 (not found) */
#define WLAN_SYS_SETPROFILE 0x1D47    /* (const u8 *ssid, len, const char *passphrase or NULL: open, auto_connect) -> 0 or error; saves, does not connect */
#define WLAN_SYS_GETPROFILE 0x1D48    /* (const u8 *ssid, len, wlan_profile_data *out, size) -> 0 or 1168 */

/* state: 0 disconnected, 1 scanning, 2 joining, 3 authenticating, 4 associating, 5 key handshake, 6 connected */
typedef struct wlan_status {
    unsigned char present, state, security, akm;
    unsigned char mac[6], bssid[6];
    unsigned char ssid[32]; unsigned char ssid_len, channel, band, signal;   /* signal: 0..100 */
    int rssi;                                 /* dBm */
    unsigned int error, reason;               /* why the last attempt failed (WIFI_ERR_*), 802.11 reason / status code */
    unsigned int scan_seq;                    /* counts finished scans */
    unsigned int scanning;
    unsigned int ip;                          /* IPv4 address of wlan0 (host byte order), 0 until DHCP is done */
    char adapter[64];
} wlan_status;

/* security: 0 open, 1 WEP, 2 WPA, 3 WPA2-Personal, 4 WPA3-Personal, 5 Enterprise, 6 OWE, 7 unknown */
#define WLAN_NET_CONNECTED   1
#define WLAN_NET_HAS_PROFILE 2
#define WLAN_NET_CONNECTABLE 4               /* a security type this system can join */
#define WLAN_NET_SAE         8               /* WPA3 offered (possibly next to WPA2) */
typedef struct wlan_network {
    unsigned char ssid[32]; unsigned char ssid_len, security, channel, band;
    unsigned char bssid[6]; unsigned char signal, flags;
    int rssi;
    unsigned char ht, vht, he, bss_count;     /* access points of this network in range */
} wlan_network;

typedef struct wlan_profile { unsigned char ssid[32]; unsigned char ssid_len, security, auto_connect, has_key; } wlan_profile;
/* One saved network, for WlanGetProfile. key: the stored secret exactly as it lies in the registry - protected
 * with the machine key (wifi_kernel.c), never the passphrase itself; kind says what is inside (1 passphrase, 2 PMK). */
typedef struct wlan_profile_data { unsigned char security, auto_connect, key_kind, key_len; unsigned char key[124]; } wlan_profile_data;
#endif
