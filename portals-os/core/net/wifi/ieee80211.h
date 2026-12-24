/*
 * ieee80211.h - the Portals 802.11 station stack (core/net/wifi), ours.
 *
 * Layers (bottom to top):
 *   driver (drivers/net/wifi/...)   wifi_ops: scan, join a BSS, send 802.11
 *                                   frames, optional key offload, power save.
 *                                   Rate control and aggregation stay in the
 *                                   device/firmware.
 *   frames.c    parse/build management frames and information elements,
 *               802.11 data <-> Ethernet (LLC/SNAP, QoS, A-MSDU receive)
 *   scan.c      the BSS table
 *   ccmp.c      AES-CCM / CCMP (with replay counters), AES-CMAC, BIP,
 *               AES key wrap
 *   wpa.c       the supplicant: WPA2-PSK 4-way and group handshakes
 *   sae.c       WPA3-Personal: SAE (dragonfly) on P-256
 *   sta.c       the station state machine, roaming, reconnect, power save,
 *               the "wlan0" network interface for the TCP/IP stack
 *
 * Threads: all 802.11 state belongs to ONE thread (the driver's "wifi"
 * thread in the kernel, the test's main loop on the host) which calls
 * wifi_run(). Other threads only (a) post requests (wifi_request_*), and
 * (b) send data frames through the netif (under the network stack's lock;
 * keys and packet numbers are changed under that lock too).
 *
 * The code uses only kglue.h and net/tls/crypto.h, so it builds into the
 * kernel and, with -DNET_HOST, into host tests (core/tests/net/wifi).
 */
#ifndef PORTALS_IEEE80211_H
#define PORTALS_IEEE80211_H

#include "../net.h"
#if !defined(NET_HOST) && !defined(PORTALS_USER_BUILD) && !defined(PORTALS_KERNEL_BUILD)
#define PORTALS_KERNEL_BUILD 1                 /* net/tls/port.h: the crypto code inside the kernel */
#endif
#include "../tls/crypto.h"

/* ---- frame control (little-endian u16 at offset 0) ------------------------ */
#define FC_TYPE_MASK   0x000C
#define FC_TYPE_MGMT   0x0000
#define FC_TYPE_CTL    0x0004
#define FC_TYPE_DATA   0x0008
#define FC_STYPE_MASK  0x00F0
#define FC_TODS        0x0100
#define FC_FROMDS      0x0200
#define FC_MOREFRAG    0x0400
#define FC_RETRY       0x0800
#define FC_PM          0x1000
#define FC_MOREDATA    0x2000
#define FC_PROTECTED   0x4000
#define FC_ORDER       0x8000
/* type | subtype */
#define FC_ASSOC_REQ    0x0000
#define FC_ASSOC_RESP   0x0010
#define FC_REASSOC_REQ  0x0020
#define FC_REASSOC_RESP 0x0030
#define FC_PROBE_REQ    0x0040
#define FC_PROBE_RESP   0x0050
#define FC_BEACON       0x0080
#define FC_DISASSOC     0x00A0
#define FC_AUTH         0x00B0
#define FC_DEAUTH       0x00C0
#define FC_ACTION       0x00D0
#define FC_PSPOLL       0x00A4
#define FC_BAR          0x0084
#define FC_DATA         0x0008
#define FC_NULLFUNC     0x0048
#define FC_QOS_DATA     0x0088
#define FC_QOS_NULL     0x00C8
#define FC_KIND(fc)     ((fc) & (FC_TYPE_MASK | FC_STYPE_MASK))

static inline u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline void wle16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static inline void wle32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

/* information element ids */
#define IE_SSID 0
#define IE_RATES 1
#define IE_DS 3
#define IE_TIM 5
#define IE_COUNTRY 7
#define IE_ERP 42
#define IE_HT_CAP 45
#define IE_RSN 48
#define IE_XRATES 50
#define IE_HT_OP 61
#define IE_EXT_CAP 127
#define IE_VHT_CAP 191
#define IE_VHT_OP 192
#define IE_RSNX 244
#define IE_MMIE 76
#define IE_VENDOR 221
#define IE_EXT 255
#define IE_EXT_HE_CAP 35
#define IE_EXT_HE_OP 36

/* capability field */
#define CAP_ESS 0x0001
#define CAP_IBSS 0x0002
#define CAP_PRIVACY 0x0010
#define CAP_SHORT_PREAMBLE 0x0020
#define CAP_SHORT_SLOT 0x0400

/* cipher / AKM suite selectors as bit numbers (suite type under OUI 00-0F-AC) */
#define CIPHER_WEP40 1
#define CIPHER_TKIP 2
#define CIPHER_CCMP 4
#define CIPHER_WEP104 5
#define CIPHER_BIP 6
#define CIPHER_GCMP 8
#define CIPHER_GCMP256 9
#define AKM_8021X 1
#define AKM_PSK 2
#define AKM_FT_PSK 4
#define AKM_8021X_SHA256 5
#define AKM_PSK_SHA256 6
#define AKM_SAE 8
#define AKM_FT_SAE 9
#define AKM_OWE 18

/* what a network needs, for people (WlanGetAvailableNetworkList, "wifi scan") */
enum { WIFI_SEC_OPEN, WIFI_SEC_WEP, WIFI_SEC_WPA, WIFI_SEC_WPA2_PSK, WIFI_SEC_WPA3_SAE, WIFI_SEC_ENTERPRISE, WIFI_SEC_OWE, WIFI_SEC_UNKNOWN };
extern const char *wifi_sec_names[];

#define WIFI_SSID_MAX 32
#define WIFI_IE_MAX 64            /* RSN / WPA IE copy kept per BSS */

typedef struct wifi_bss {
    u8  bssid[6];
    u8  ssid[WIFI_SSID_MAX + 1]; u8 ssid_len;      /* NUL-terminated for printing; may hold any bytes */
    u8  channel, band;                             /* band: 0 = 2.4 GHz, 1 = 5 GHz, 2 = 6 GHz */
    u16 freq;                                      /* MHz */
    s8  rssi;                                      /* dBm */
    u16 capab, beacon_int;
    u8  sec;                                       /* WIFI_SEC_* */
    u32 akms, pairwise;                            /* bit masks: 1 << AKM_* / 1 << CIPHER_* (RSN IE) */
    u8  group, group_mgmt;                         /* CIPHER_* */
    u8  mfpc, mfpr;                                /* management frame protection capable / required */
    u8  wpa1;                                      /* has a WPA (v1) vendor IE */
    u32 wpa1_pairwise; u8 wpa1_group;
    u8  rsn_ie[WIFI_IE_MAX]; u8 rsn_ie_len;        /* whole element (id, len, body), as in the beacon */
    u8  rsnxe[8]; u8 rsnxe_len;                    /* whole RSNX element */
    u8  sae_h2e, sae_h2e_only;                     /* RSNXE bit 5; BSS membership selector 123 */
    u8  wmm;                                       /* WMM / QoS */
    u8  ht, vht, he;                               /* capabilities seen */
    u16 ht_cap; u8 ht_ampdu; u8 ht_mcs[4];         /* HT capability info, A-MPDU parameters, RX MCS bitmap (4 streams) */
    u8  ht_width40;                                /* HT operation: 40 MHz in use */
    u32 vht_cap; u16 vht_mcs_rx; u8 vht_width;     /* VHT capability info, RX MCS map, operation width (0: 20/40, 1: 80, 2: 160, 3: 80+80) */
    u8  he_mac[6], he_phy[11];
    u8  nss;                                       /* spatial streams (from the MCS sets) */
    u8  rates[16]; u8 nrates;                      /* supported + extended rates (500 kb/s units, bit 7 = basic) */
    u8  dtim_period;
    u8  erp;
    u8  country[3];
    u8  from_probe;                                /* a probe response gave us this (hidden SSIDs resolved) */
    u64 last_seen;                                 /* ng_now_ms() */
    u64 tsf;
    u32 rx_dev_time;                               /* the device's clock when that beacon arrived (drivers that need it) */
} wifi_bss;

/* ---- parsing -------------------------------------------------------------- */
const u8 *wifi_ie_find(const u8 *ies, int len, u8 id);                    /* -> element (id, len, body) or NULL */
const u8 *wifi_ie_find_vendor(const u8 *ies, int len, u32 oui_type);      /* oui_type: 0x0050F201 = WPA */
const u8 *wifi_ie_find_ext(const u8 *ies, int len, u8 ext_id);
int  wifi_parse_rsn(const u8 *body, int len, int wpa1, u32 *pairwise, u8 *group, u32 *akms, u16 *caps, u8 *group_mgmt);
/* A beacon or probe response -> bss (0), or -1 if malformed. chan_hint / band_hint: where it was received (0 = unknown). */
int  wifi_parse_beacon(const u8 *frame, int len, wifi_bss *bss, int chan_hint, int band_hint, int rssi, u64 now);
int  wifi_chan_to_freq(int chan, int band);
int  wifi_freq_to_chan(int freq, int *band);

/* ---- building management frames (each returns the frame length) ------------ */
#define WIFI_FRAME_MAX 2400
int wifi_build_hdr(u8 *f, u16 fc, const u8 *a1, const u8 *a2, const u8 *a3, u16 seq);
int wifi_build_probe_req(u8 *f, const u8 *sa, const u8 *ssid, int ssid_len, int band, u16 seq, const u8 *ht_cap26);
int wifi_build_auth(u8 *f, const u8 *bssid, const u8 *sa, u16 alg, u16 trans, u16 status, const u8 *body, int body_len, u16 seq);
int wifi_build_deauth(u8 *f, u16 fc, const u8 *bssid, const u8 *sa, u16 reason, u16 seq);
struct wifi_dev;
int wifi_build_assoc_req(u8 *f, struct wifi_dev *dev, const wifi_bss *bss, const u8 *rsn_ie, int rsn_len,
                         const u8 *prev_ap /* reassociation, or NULL */, int with_rsnxe, u16 seq);
int wifi_build_rsn_ie(u8 *out, const wifi_bss *bss, int akm, int mfp, const u8 *pmkid /* 16 bytes or NULL */);

/* ---- data frames ------------------------------------------------------------ */
/* Ethernet (dst, src, type, payload) -> 802.11 data frame to the AP (ToDS),
 * QoS data when qos; returns the length, hdrlen in *hdrlen. No encryption. */
int wifi_eth_to_80211(u8 *out, const u8 *eth, int len, const u8 *bssid, int qos, int tid, u16 seq, int protect, int *hdrlen);
/* One MSDU (after the 802.11 header, decrypted) -> Ethernet frame; returns the
 * length or -1. da/sa: from the 802.11 header. */
int wifi_msdu_to_eth(u8 *out, int max, const u8 *da, const u8 *sa, const u8 *msdu, int len);
/* A-MSDU: calls fn for every subframe as an Ethernet frame; returns the count or -1 */
typedef void (*wifi_eth_fn)(void *ctx, const u8 *eth, int len);
int wifi_amsdu_split(const u8 *body, int len, const u8 *own_addr, const u8 *bssid, wifi_eth_fn fn, void *ctx);
int wifi_hdrlen(const u8 *f, int len);                                     /* 24/26/30/32 (+4 with HT control), or -1 */

/* ---- crypto (ccmp.c) --------------------------------------------------------- */
/* generic AES-CCM (RFC 3610): L = 15 - nonce_len, tag M bytes. Encrypt: out gets len + M bytes. */
void aes_ccm_seal(const aes_key *k, const u8 *nonce, int nonce_len, const u8 *aad, int aad_len,
                  const u8 *in, int len, u8 *out, int M);
int  aes_ccm_open(const aes_key *k, const u8 *nonce, int nonce_len, const u8 *aad, int aad_len,
                  const u8 *in, int len /* incl. tag */, u8 *out, int M);         /* plaintext length or -1 */
void aes_cmac(const aes_key *k, const u8 *data, size_t len, u8 mac[16]);          /* RFC 4493 */
int  aes_wrap(const aes_key *kek, const u8 *in, int len, u8 *out);                /* RFC 3394; len multiple of 8; out len + 8 */
int  aes_unwrap(const aes_key *kek, const u8 *in, int len, u8 *out);              /* 0 ok (out len - 8), -1 bad integrity */
/* CCMP-128 on a whole 802.11 frame (header + plaintext body). Encrypt inserts the
 * 8-byte CCMP header after the 802.11 header and appends the 8-byte MIC:
 * returns the new length. Decrypt removes both: returns the new length, or -1
 * (bad MIC); *pn gets the packet number. */
int  ccmp_encrypt(const aes_key *tk, u8 *frame, int len, int hdrlen, u64 pn, int keyid);
int  ccmp_decrypt(const aes_key *tk, u8 *frame, int len, int hdrlen, u64 *pn);
/* BIP-CMAC-128 (management frame protection of group-addressed deauth/disassoc):
 * 1 if the MMIE at the end of the frame is right; *ipn = its packet number, *keyid. */
int  bip_verify(const aes_key *igtk, const u8 *frame, int len, u64 *ipn, int *keyid);
void bip_protect(const aes_key *igtk, u8 *frame, int *len, u64 ipn, int keyid);   /* appends the MMIE (tests, AP side) */

/* ---- supplicant (wpa.c) -------------------------------------------------------- */
void wpa_psk_to_pmk(const char *passphrase, const u8 *ssid, int ssid_len, u8 pmk[32]);   /* PBKDF2-HMAC-SHA1, 4096 rounds */
void wpa_prf_sha1(const u8 *key, int klen, const char *label, const u8 *data, int dlen, u8 *out, int olen);   /* IEEE 802.11 12.7.1.2 */
void wpa_kdf_sha256(const u8 *key, int klen, const char *label, const u8 *data, int dlen, u8 *out, int olen); /* 12.7.1.7.2 */
typedef struct { u8 kck[16], kek[16], tk[16]; } wpa_ptk;
void wpa_derive_ptk(const u8 *pmk, int pmk_len, const u8 *aa, const u8 *spa, const u8 *anonce, const u8 *snonce, int akm, wpa_ptk *ptk);
/* MIC of an EAPOL-Key frame (its MIC field zeroed by the caller): key descriptor
 * version 1 = HMAC-MD5 (not supported), 2 = HMAC-SHA1-128, 3 / 0 = AES-128-CMAC */
int  wpa_eapol_mic(const u8 kck[16], int ver, const u8 *eapol, int len, u8 mic[16]);

#define WPA_REPLAY_TIDS 17         /* 16 TIDs + management */
typedef struct wifi_key {
    u8  valid, keyid, hw;          /* hw: the device does the cipher (offload) */
    u8  raw[16];
    aes_key aes;
    u64 tx_pn;                     /* last packet number used */
    u64 rx_pn[WPA_REPLAY_TIDS];    /* highest packet number seen per TID */
} wifi_key;

enum { WPA_IDLE, WPA_WAIT_M1, WPA_WAIT_M3, WPA_DONE, WPA_FAILED };
typedef struct wpa_sm {
    int state, akm, mfp;
    u8  pmk[32]; int pmk_len;
    u8  aa[6], spa[6];
    u8  anonce[32], snonce[32];
    u8  replay[8]; int replay_valid;
    wpa_ptk ptk, tptk; int ptk_valid, tptk_valid;
    u8  rsn_ie[WIFI_IE_MAX]; int rsn_ie_len;          /* ours, as sent in the (re)association request */
    u8  rsnxe[8]; int rsnxe_len;                      /* ours, if sent */
    u8  ap_rsn_ie[WIFI_IE_MAX]; int ap_rsn_ie_len;    /* from the beacon: message 3 must carry the same */
    u8  ap_rsnxe[8]; int ap_rsnxe_len;
    u8  gtk[32]; int gtk_len, gtk_idx; u8 gtk_rsc[8];
    u8  igtk[16]; int igtk_idx, igtk_valid; u8 igtk_ipn[6];
    int m1_count, m3_count, group_rekeys, mic_failures;
    int install_ptk, install_gtk, install_igtk;       /* set by wpa_rx_eapol: the caller installs keys */
    int key_ver;
} wpa_sm;
void wpa_sm_start(wpa_sm *s, const u8 *pmk, int pmk_len, const u8 *aa, const u8 *spa, int akm, int mfp,
                  const u8 *our_rsn_ie, int our_len, const u8 *ap_rsn_ie, int ap_len);
/* One received EAPOL frame (802.1X header first). Returns the length of the
 * reply written to out (an EAPOL frame to send to the AP), 0 if none, -1 if
 * the frame was dropped (bad MIC, replay, wrong state...). */
int  wpa_rx_eapol(wpa_sm *s, const u8 *eapol, int len, u8 *out, int max);
const char *wpa_last_error(void);

/* ---- SAE (sae.c) ------------------------------------------------------------------ */
typedef struct sae_ctx {
    int state, h2e, group;
    u8  own[6], peer[6];
    u8  pwe[65];                       /* uncompressed point */
    u8  rand[32], mask[32], own_scalar[32], own_elem[64], peer_scalar[32], peer_elem[64];
    u8  kck[32], pmk[32], pmkid[16];
    u16 send_confirm; int sync;
    u8  token[128]; int token_len;     /* anti-clogging token */
    char password[64]; u8 ssid[32]; int ssid_len;
} sae_ctx;
int  sae_init(sae_ctx *c, const u8 *own, const u8 *peer, const char *password, const u8 *ssid, int ssid_len, int h2e);   /* derives the PWE */
int  sae_build_commit(sae_ctx *c, u8 *out);                 /* body of the authentication frame (after status) -> length */
int  sae_rx_commit(sae_ctx *c, const u8 *body, int len);    /* 0 ok, -1 reject */
int  sae_build_confirm(sae_ctx *c, u8 *out);
int  sae_rx_confirm(sae_ctx *c, const u8 *body, int len);   /* 0 ok: pmk and pmkid are valid */
int  sae_derive_pwe_hnp(const u8 *a1, const u8 *a2, const char *password, u8 pwe[65]);
int  sae_derive_pt_h2e(const u8 *ssid, int ssid_len, const char *password, const char *identifier, u8 pt[65]);
int  sae_derive_pwe_h2e(const u8 pt[65], const u8 *a1, const u8 *a2, u8 pwe[65]);
/* for tests / the simulated AP: fixed private values instead of random ones */
extern const u8 *sae_test_rand, *sae_test_mask;

/* ---- the driver interface ----------------------------------------------------------- */
#define WIFI_MAX_SCAN_SSIDS 4
#define WIFI_MAX_CHANNELS 64
struct wifi_caps;
typedef struct wifi_chan { u8 chan, band; u8 flags; } wifi_chan;       /* flags: WIFI_CHAN_* */
#define WIFI_CHAN_PASSIVE 1        /* no probe requests here (DFS / regulatory) */
#define WIFI_CHAN_DFS     2        /* radar channel: passive for ever, whatever is heard there */
#define WIFI_CHAN_HINT    4        /* passive by the world-safe rules, but an access point heard there allows probing */
/* Regulatory (scan.c). We know no country, so the rules are the ones that are legal everywhere:
 * 2.4 GHz channels 1-11 active, 12-13 listen only, 14 never; 5 GHz 36-48 and 149-165 listen
 * only until an access point is heard on the channel; 52-144 (DFS, radar) listen only, always;
 * 6 GHz listen only; anything else is not used. A device's own flags (its firmware's or
 * NVM's idea of the law) can only make this stricter. */
int  wifi_regulatory_flags(int chan, int band);            /* WIFI_CHAN_* bits, or -1: do not use this channel */
void wifi_regulatory_apply(struct wifi_caps *caps);        /* called by wifi_attach on the device's channel list */
typedef struct wifi_scan_req {
    int passive;
    int n_ssids; struct { u8 ssid[WIFI_SSID_MAX]; u8 len; } ssids[WIFI_MAX_SCAN_SSIDS];   /* 0: wildcard only */
    int n_chans; wifi_chan chans[WIFI_MAX_CHANNELS];                    /* 0: every channel the device has */
    int dwell_active_ms, dwell_passive_ms;
} wifi_scan_req;

typedef struct wifi_rxinfo { s8 rssi; u8 chan, band; u8 decrypted; u32 dev_time; } wifi_rxinfo;   /* decrypted: the device removed the cipher (header + MIC still there if 2) */
#define WIFI_TX_MGMT  1
#define WIFI_TX_EAPOL 2            /* send at a robust rate, do not aggregate */
#define WIFI_TX_NOACK 4

struct wifi_dev;
typedef struct wifi_ops {
    /* Start a scan; found beacons / probe responses come through wifi_rx(), the
     * end through wifi_scan_done(). A soft-MAC driver may leave it NULL: then
     * the stack scans itself with set_channel + probe requests. */
    int  (*scan)(struct wifi_dev *d, const wifi_scan_req *req);
    int  (*set_channel)(struct wifi_dev *d, int chan, int band);
    /* Prepare to talk to this BSS (channel, BSSID filter, a station entry for
     * the AP): after it, frames to the AP can be sent. May block. */
    int  (*join)(struct wifi_dev *d, const wifi_bss *bss);
    /* The association is complete (aid) or gone (assoc = 0). May block. */
    int  (*set_assoc)(struct wifi_dev *d, const wifi_bss *bss, int assoc, u16 aid);
    int  (*leave)(struct wifi_dev *d);
    /* One complete 802.11 frame (no FCS). Never blocks: 0, or -1 if the queue is full. */
    int  (*tx)(struct wifi_dev *d, const u8 *frame, int len, u32 flags);
    /* Key offload hook: 1 = the device encrypts/decrypts with it, 0 = software
     * (the stack does CCMP), < 0 error. NULL: software. pairwise: 1 PTK, 0 GTK, 2 IGTK. */
    int  (*set_key)(struct wifi_dev *d, int pairwise, int keyid, const u8 *key, int len, const u8 *rsc);
    int  (*set_power_save)(struct wifi_dev *d, int on);     /* 1: the device handles power save itself */
    void (*service)(struct wifi_dev *d);                    /* handle interrupts: RX frames -> wifi_rx() */
    void (*dump)(struct wifi_dev *d);                       /* driver state for "wifi debug" */
    /* A block ack session for received A-MPDUs on this TID starts (the device
     * must answer with BlockAck frames from now on; frames may then arrive out
     * of order and the stack reorders them) or stops. NULL or < 0: the stack
     * declines the access point's ADDBA request. */
    int  (*ampdu_rx)(struct wifi_dev *d, int tid, int start, u16 ssn, int buf_size);
} wifi_ops;

/* what the device can do (filled by the driver before wifi_attach) */
typedef struct wifi_caps {
    u8  bands;                     /* bit 0: 2.4 GHz, bit 1: 5 GHz, bit 2: 6 GHz */
    u8  ht, vht, he;
    u16 ht_cap; u8 ht_ampdu; u8 ht_mcs[16];
    u32 vht_cap; u16 vht_mcs_rx, vht_mcs_tx;
    u8  streams;
    int n_chans; wifi_chan chans[WIFI_MAX_CHANNELS];
    char country[3];
} wifi_caps;

/* ---- A-MPDU receive: one reordering buffer per TID with a block ack session --------------- */
#define WIFI_BA_WIN 64
typedef struct wifi_ba_slot { u8 *f; u16 len; u8 hdrlen, has_pn; u64 pn; } wifi_ba_slot;
typedef struct wifi_ba {
    u8  active;
    u16 head, win, stored;         /* next sequence number to deliver; window (a power of two <= 64); frames waiting */
    u64 hole_since;                /* a frame is missing in front of stored ones since then */
    wifi_ba_slot slot[WIFI_BA_WIN];
} wifi_ba;

/* ---- the station ---------------------------------------------------------------------- */
enum { WIFI_DISCONNECTED, WIFI_SCANNING, WIFI_JOINING, WIFI_AUTHENTICATING, WIFI_ASSOCIATING,
       WIFI_HANDSHAKE, WIFI_CONNECTED };
extern const char *wifi_state_names[];
/* why the last connection attempt failed / the link went away */
enum { WIFI_OK, WIFI_ERR_NOT_FOUND, WIFI_ERR_AUTH_TIMEOUT, WIFI_ERR_AUTH_REJECTED, WIFI_ERR_ASSOC_TIMEOUT,
       WIFI_ERR_ASSOC_REJECTED, WIFI_ERR_HANDSHAKE_TIMEOUT /* usually: wrong passphrase */, WIFI_ERR_DEAUTH,
       WIFI_ERR_BEACON_LOSS, WIFI_ERR_UNSUPPORTED, WIFI_ERR_DRIVER, WIFI_ERR_USER, WIFI_ERR_WRONG_KEY };
extern const char *wifi_err_names[];

#define WIFI_BSS_MAX 64
typedef struct wifi_profile {
    u8  ssid[WIFI_SSID_MAX + 1]; u8 ssid_len;
    u8  sec;                       /* WIFI_SEC_OPEN / WPA2_PSK / WPA3_SAE (0xFF: whatever the network offers) */
    u8  have_pmk; u8 pmk[32];      /* WPA2: PBKDF2 of the passphrase (what is stored) */
    char password[64];             /* SAE needs the password itself; empty if only the PMK is known */
    u8  have_bssid; u8 bssid[6];
    u8  auto_connect;
} wifi_profile;

typedef struct wifi_dev {
    const wifi_ops *ops;
    void *drv;
    const char *name;              /* "Intel Wi-Fi 6 AX200" */
    u8  mac[6];
    wifi_caps caps;
    netif *nif;                    /* "wlan0" */

    /* state machine (owned by the wifi thread) */
    int state, last_error;
    u16 last_reason, last_status;  /* 802.11 reason / status code of the last failure */
    u64 state_at, timer_at;        /* when the state began / next timeout */
    int tries;
    wifi_bss bss_table[WIFI_BSS_MAX]; int n_bss;
    wifi_bss bss;                  /* the BSS we are joining / connected to */
    u16 aid;
    wifi_profile prof; int have_prof;       /* what we want to be connected to */
    int reconnects, reconnect_tries; u64 reconnect_at;
    int auto_reconnect;
    wpa_sm wpa;
    sae_ctx *sae;
    u8  our_rsn[WIFI_IE_MAX]; int our_rsn_len;      /* the RSN element of our association request */
    int akm, mfp, use_rsnxe;                         /* negotiated for this association */
    int reassoc; u8 prev_bssid[6];                   /* roaming: reassociation from that AP */
    int auth_trans;                                  /* SAE: 1 commit sent, 2 confirm sent */
    wifi_key ptk, gtk[4], igtk[2];          /* gtk by key id; igtk[keyid - 4] */
    int keys_installed;
    u16 seq_mgmt, seq_data;
    u16 last_seq[WPA_REPLAY_TIDS]; u8 last_seq_valid[WPA_REPLAY_TIDS];   /* duplicate detection */
    /* scanning */
    int scanning, scan_internal, scan_seq; u64 scan_started, scan_done_at;
    int soft_scan_idx; u64 soft_scan_next; wifi_scan_req scan_req;
    /* connected */
    u64 last_beacon, last_rx, last_tx, last_roam_scan, low_rssi_since; int roam_pending;
    s8  rssi_avg;
    int ps_wanted, ps_on, ps_dozing; u64 ps_idle_since;
    u8  sa_query_tid[2];
    /* requests from other threads (under the stack lock) */
    int req_scan, req_connect, req_disconnect; wifi_profile req_prof;
    /* counters */
    u32 rx_mgmt, rx_data, rx_decrypt_fail, rx_replay, rx_dropped, tx_data, tx_fail, rx_amsdu, roams, beacons;
    wifi_ba ba[8];                 /* by TID */
    u32 rx_reordered, rx_ba_dup, rx_ba_timeout, ba_sessions;
    void (*on_change)(struct wifi_dev *d);  /* state changed (kernel glue: registry status, events) */
} wifi_dev;

/* drivers */
int  wifi_attach(wifi_dev *d);                         /* registers "wlan0" with the stack; 0 ok */
void wifi_rx(wifi_dev *d, const u8 *frame, int len, const wifi_rxinfo *ri);   /* any received 802.11 frame */
void wifi_scan_done(wifi_dev *d);
void wifi_beacon_loss(wifi_dev *d, int missed);        /* firmware-detected */
void wifi_run(wifi_dev *d);                            /* one turn of the state machine: service + timers */
/* users (any thread) */
wifi_dev *wifi_primary(void);
int  wifi_request_scan(wifi_dev *d);
int  wifi_request_connect(wifi_dev *d, const wifi_profile *p);
int  wifi_request_disconnect(wifi_dev *d);
int  wifi_get_bss_list(wifi_dev *d, wifi_bss *out, int max);    /* a snapshot; returns the count */
void wifi_make_profile(wifi_profile *p, const char *ssid, const char *passphrase);   /* passphrase NULL/"" = open; derives the PMK */
int  wifi_signal_percent(int rssi);
void wifi_set_power_save(wifi_dev *d, int on);
/* internals shared between the files */
wifi_bss *wifi_bss_find(wifi_dev *d, const u8 *bssid);
wifi_bss *wifi_bss_update(wifi_dev *d, const wifi_bss *b);
wifi_bss *wifi_bss_best(wifi_dev *d, const u8 *ssid, int ssid_len, const u8 *bssid, const u8 *not_bssid);
void wifi_bss_expire(wifi_dev *d, u64 now, u64 max_age);
int  wifi_chan_active_now(wifi_dev *d, const wifi_chan *c, u64 now);
int  wifi_send_eth(wifi_dev *d, const u8 *eth, int len, int eapol);
void wifi_random(u8 *out, int n);                      /* cryptographic random bytes (glue) */
int  wifi_log_level(void);
extern int wifi_verbose;

#define WLOG(...) kprintf("[wifi] " __VA_ARGS__)
#define WDBG(...) do { if (wifi_verbose) kprintf("[wifi] " __VA_ARGS__); } while (0)

#endif
