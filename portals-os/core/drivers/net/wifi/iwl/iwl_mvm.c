/*
 * iwl_mvm.c - talking to Intel's "MVM" firmware: the start-up conversation,
 * the NVM (MAC address, bands, channels), scans, and the contexts a station
 * needs (PHY = channel, MAC = our interface, binding = MAC on PHY, station =
 * the access point), sending frames and what comes back (received frames,
 * TX results, notifications).
 *
 * What the firmware does for us: scanning, timing, rate control (TLC),
 * retries, power save. What it does NOT do here: encryption - frames are
 * given to it already CCMP-encrypted by core/net/wifi and it is told not to
 * touch them (no keys are installed), so there is one cipher implementation
 * to trust. A-MPDU sessions are not set up (the stack declines ADDBA).
 *
 * The firmware checks every command; a command it does not like stops it
 * with an "assert" and an error interrupt. Then iwl_dump_error() prints the
 * error tables - the lines to send back when something fails on real
 * hardware.
 *
 * ************************************************************************
 * UNTESTED ON HARDWARE. This driver has only ever talked to the simulated
 * card of tests/net/wifi/iwlsim.c, which was written from the same
 * understanding of the firmware interface - it cannot catch a fact both
 * got wrong. Expect the first start on a real card to stop somewhere;
 * README.md says what to send back.
 * ************************************************************************
 */
#include "iwl.h"

/* the sizes the firmware expects (checked against the reference definitions, see README.md) */
_Static_assert(sizeof(mac_ctx_cmd) == 148 && sizeof(add_sta_cmd) == 48 && sizeof(binding_cmd) == 28, "context commands");
_Static_assert(sizeof(phy_ctx_cmd) == 28 && sizeof(phy_ctx_cmd_uhb) == 32 && sizeof(rlc_config_cmd) == 32, "PHY context commands");
_Static_assert(sizeof(scan_general) == 36 && sizeof(scan_channels) == 540 && sizeof(scan_probe) == 1344 && sizeof(scan_req_umac) == 1940, "scan request");
_Static_assert(sizeof(rx_mpdu_desc) == RX_DESC_SIZE_V3 && sizeof(tx_cmd_gen2) == 20 && sizeof(tx_cmd_gen3) == 28, "RX/TX descriptors");
_Static_assert(sizeof(tlc_config_v3) == 28 && sizeof(tlc_config_v4) == 28 && sizeof(mac_power_cmd) == 40, "TLC / power commands");
_Static_assert(sizeof(nvm_get_info_rsp) == 468 && sizeof(alive_resp) == 128 && sizeof(session_prot_cmd) == 24, "NVM / alive / session protection");
_Static_assert(sizeof(time_quota_cmd) == 48 && sizeof(tx_queue_cfg_cmd) == 24 && sizeof(scd_queue_cfg_cmd) == 36 && sizeof(mcast_filter_cmd) == 12 && sizeof(scan_config) == 12, "misc commands");

const iwl_cfg iwl_cfgs[] = {
    { 0x2723, "Intel Wi-Fi 6 AX200", "iwlwifi-cc-a0-", NULL, NULL, 0, 0, 0x380 },
    { 0x02F0, "Intel Wi-Fi 6 AX201 (Comet Lake)", "iwlwifi-QuZ-a0-hr-b0-", "iwlwifi-Qu-c0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0x06F0, "Intel Wi-Fi 6 AX201 (Comet Lake)", "iwlwifi-QuZ-a0-hr-b0-", "iwlwifi-Qu-c0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0xA0F0, "Intel Wi-Fi 6 AX201 (Tiger Lake)", "iwlwifi-QuZ-a0-hr-b0-", "iwlwifi-Qu-c0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0x43F0, "Intel Wi-Fi 6 AX201 (Tiger Lake-H)", "iwlwifi-QuZ-a0-hr-b0-", "iwlwifi-Qu-c0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0x34F0, "Intel Wi-Fi 6 AX201 (Ice Lake)", "iwlwifi-Qu-c0-hr-b0-", "iwlwifi-Qu-b0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0x4DF0, "Intel Wi-Fi 6 AX201 (Jasper Lake)", "iwlwifi-Qu-c0-hr-b0-", "iwlwifi-QuZ-a0-hr-b0-", NULL, 0, 1, 0x380 },
    { 0x2725, "Intel Wi-Fi 6E AX210", "iwlwifi-ty-a0-gf-a0-", NULL, "iwlwifi-ty-a0-gf-a0.pnvm", 1, 0, 0x30 },
    { 0x51F0, "Intel Wi-Fi 6E AX211 (Alder Lake-P)", "iwlwifi-so-a0-gf-a0-", "iwlwifi-so-a0-hr-b0-", "iwlwifi-so-a0-gf-a0.pnvm", 1, 1, 0x30 },
    { 0x51F1, "Intel Wi-Fi 6E AX211 (Raptor Lake-P)", "iwlwifi-so-a0-gf-a0-", "iwlwifi-so-a0-hr-b0-", "iwlwifi-so-a0-gf-a0.pnvm", 1, 1, 0x30 },
    { 0x54F0, "Intel Wi-Fi 6E AX211 (Alder Lake-N)", "iwlwifi-so-a0-gf-a0-", "iwlwifi-so-a0-hr-b0-", "iwlwifi-so-a0-gf-a0.pnvm", 1, 1, 0x30 },
    { 0x7A70, "Intel Wi-Fi 6E AX211 (Alder Lake-S)", "iwlwifi-so-a0-gf-a0-", "iwlwifi-so-a0-hr-b0-", "iwlwifi-so-a0-gf-a0.pnvm", 1, 1, 0x30 },
    { 0x7AF0, "Intel Wi-Fi 6E AX211 (Alder Lake-S)", "iwlwifi-so-a0-gf-a0-", "iwlwifi-so-a0-hr-b0-", "iwlwifi-so-a0-gf-a0.pnvm", 1, 1, 0x30 },
    { 0, NULL, NULL, NULL, NULL, 0, 0, 0 }
};

const iwl_cfg *iwl_find_cfg(u16 device)
{
    for (const iwl_cfg *c = iwl_cfgs; c->device; c++) if (c->device == device) return c;
    return NULL;
}

/* the channels the NVM's channel profile array talks about, in its order */
static const u8 nvm_channels[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92, 96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165, 169, 173, 177, 181 };

/* ---- received packets --------------------------------------------------------------------- */
static void defer_frame(iwl_softc *sc, const u8 *f, int len, int rssi, int chan, u32 time)
{
    int next = (sc->defer_head + 1) % 64;
    if (!sc->defer_buf || next == sc->defer_tail || len > 4096) { sc->wd.rx_dropped++; return; }
    memcpy(sc->defer_buf + (size_t)sc->defer_head * 4096, f, (size_t)len);
    sc->defer[sc->defer_head].len = (u16)len; sc->defer[sc->defer_head].rssi = (s8)rssi;
    sc->defer[sc->defer_head].chan = (u8)chan; sc->defer[sc->defer_head].time = time;
    sc->defer_head = next;
}

static void rx_mpdu(iwl_softc *sc, const u8 *d, int len)
{
    const rx_mpdu_desc *desc = (const rx_mpdu_desc *)d;
    int dsz = sc->rx_v3 ? RX_DESC_SIZE_V3 : RX_DESC_SIZE_V1;
    if (len < dsz) return;
    int mlen = desc->mpdu_len;
    if (mlen < 10 || dsz + mlen > len) { sc->rx_crc_err++; return; }
    if ((desc->status & (RX_MPDU_STATUS_CRC_OK | RX_MPDU_STATUS_OVERRUN_OK)) != (RX_MPDU_STATUS_CRC_OK | RX_MPDU_STATUS_OVERRUN_OK)) { sc->rx_crc_err++; return; }
    u8 ea = sc->rx_v3 ? desc->v3.energy_a : desc->v1.energy_a, eb = sc->rx_v3 ? desc->v3.energy_b : desc->v1.energy_b;
    u8 chan = sc->rx_v3 ? desc->v3.channel : desc->v1.channel;
    u32 time = sc->rx_v3 ? desc->v3.gp2_on_air_rise : desc->v1.gp2_on_air_rise;
    int ra = ea ? -(int)ea : -127, rb = eb ? -(int)eb : -127, rssi = ra > rb ? ra : rb;
    const u8 *f = d + dsz;
    sc->rx_frames++;
    if (desc->mac_flags2 & RX_MPDU_MFLG2_PAD) {            /* two bytes after the 802.11 header keep the body aligned: take them out */
        static u8 tmp[4096];
        int hl = wifi_hdrlen(f, mlen);
        if (hl < 0 || mlen < hl + 2) return;
        memcpy(tmp, f, (size_t)hl);
        memcpy(tmp + hl, f + hl + 2, (size_t)(mlen - hl - 2));
        defer_frame(sc, tmp, mlen - 2, rssi, chan, time);
    } else defer_frame(sc, f, mlen, rssi, chan, time);
}

void iwl_rx_notif(iwl_softc *sc, const iwl_rx_packet *pkt, int len)
{
    u32 id = pkt->hdr.code;
    const u8 *d = pkt->data;
    int n = len - 4;
    if (pkt->hdr.group && pkt->hdr.group < 0x40 && !(pkt->hdr.group & 0x40) && pkt->hdr.group != GRP_LONG) id = WIDE(pkt->hdr.group, pkt->hdr.code);
    switch (id) {
    case CMD_ALIVE: {
        const alive_resp *a = (const alive_resp *)d;
        if (n < (int)(sizeof *a - 12)) {   /* version 4 ends before the SKU id */ ILOG("alive notification too short (%d bytes)\n", n); break; }
        sc->error_tbl[0] = a->lmac[0].dbg.error_event_table_ptr & ~3u;
        sc->error_tbl[1] = a->lmac[1].dbg.error_event_table_ptr & ~3u;
        sc->umac_error_tbl = a->umac.dbg.error_info_addr & ~3u;
        if (n >= (int)sizeof *a) memcpy(sc->sku_id, a->sku_id, 12);
        ILOG("firmware alive: status %04x, LMAC %u.%u, UMAC %u.%u\n", a->status, a->lmac[0].ucode_major, a->lmac[0].ucode_minor, a->umac.umac_major, a->umac.umac_minor);
        if (a->status == ALIVE_STATUS_OK) sc->alive = 1; else { ILOG("alive status is not OK\n"); sc->fw_error = 1; }
        break;
    }
    case CMD_INIT_COMPLETE: sc->init_complete = 1; break;
    case CMD_PNVM_INIT_COMPLETE: sc->pnvm_done = 1; if (n >= 4 && le32(d)) ILOG("the firmware rejected the PNVM data (status %08x)\n", le32(d)); break;
    case CMD_RX_MPDU: rx_mpdu(sc, d, n); break;
    case CMD_TX: {
        /* the result of one frame: byte 0 = frame count, the status word sits 40 bytes in */
        iwl_txq *q = &sc->txq[1];
        NET_LOCK();
        q->done = (pkt->hdr.idx + 1) % TX_RING;
        if (q->queued) q->queued--;
        NET_UNLOCK();
        sc->tx_done++;
        if (n >= 44) { u32 st = le16(d + 40) & TX_STATUS_MSK; if (st != TX_STATUS_SUCCESS && st != TX_STATUS_DIRECT_DONE) { sc->tx_failed++; IDBG("frame not delivered (TX status %02x)\n", st); } }
        break;
    }
    case CMD_SCAN_COMPLETE_UMAC:
        if (sc->scan_running) { sc->scan_running = 0; sc->ev_scan_done = 1; }
        break;
    case CMD_MISSED_BEACONS:
        if (n >= (int)sizeof(missed_beacons_notif)) {
            const missed_beacons_notif *m = (const missed_beacons_notif *)d;
            if (m->consec_since_last_rx >= 20) sc->ev_beacon_loss = (int)m->consec_since_last_rx;
        }
        break;
    case CMD_SESSION_PROTECTION_NOTIF: if (n >= 16 && le32(d + 8)) sc->session_prot_started = 1; break;
    case CMD_REPLY_ERROR:
        ILOG("the firmware reports an error for command %02x: type %08x, sequence %04x\n", n >= 5 ? d[4] : 0, n >= 4 ? le32(d) : 0, n >= 8 ? le16(d + 6) : 0);
        break;
    case CMD_CARD_STATE_NOTIF: if (n >= 4) { sc->rfkill = le32(d) & 1; ILOG("card state: radio %s\n", sc->rfkill ? "off (RF-kill)" : "on"); } break;
    case CMD_STATISTICS_NOTIF: case CMD_TLC_MNG_UPDATE_NOTIF: case CMD_DEBUG_LOG_MSG: case CMD_RX_PHY: break;
    default: sc->notif_unknown++; IDBG("notification %03x (%d bytes) ignored\n", id, n); break;
    }
}

/* ---- start-up ---------------------------------------------------------------------------------- */
static int load_firmware(iwl_softc *sc)
{
    char name[64];
    u8 *data; u32 len;
    if (sc->fw.file) return 0;
    for (int alt = 0; alt < 2; alt++) {
        const char *pre = alt ? sc->cfg->fw_prefix2 : sc->cfg->fw_prefix;
        if (!pre) continue;
        for (int api = IWL_FW_API_MAX; api >= IWL_FW_API_MIN; api--) {
            fmt_snprintf(name, sizeof name, "%s%d.ucode", pre, api);
            if (iwl_os_read_file(sc, name, &data, &len) != 0) continue;
            if (iwl_fw_parse(&sc->fw, data, len, name) == 0) return 0;
            iwl_os_free_file(sc, data);
            memset(&sc->fw, 0, sizeof sc->fw);
        }
    }
    ILOG("no firmware for the %s: copy %s%d.ucode (any version from %d to %d; from the linux-firmware collection) to C:\\PORTALS\\FIRMWARE\n",
         sc->cfg->name, sc->cfg->fw_prefix, IWL_FW_API_MAX, IWL_FW_API_MIN, IWL_FW_API_MAX);
    if (sc->cfg->pnvm) ILOG("this card also needs %s there\n", sc->cfg->pnvm);
    return -1;
}

static int load_pnvm(iwl_softc *sc)
{
    const u8 *p; u32 pl = 0;
    if (!sc->pnvm && sc->cfg->pnvm && iwl_os_read_file(sc, sc->cfg->pnvm, &sc->pnvm, &sc->pnvm_len) != 0) {
        sc->pnvm = NULL;
        ILOG("%s not found: continuing without it (the firmware may refuse to finish its start-up)\n", sc->cfg->pnvm);
    }
    if (sc->pnvm && !sc->pnvm_dma) {
        u8 *tmp = kmalloc(sc->pnvm_len);
        if (tmp && iwl_pnvm_find(sc->pnvm, sc->pnvm_len, sc->hw_rev, sc->sku_id, &p, &pl, tmp, sc->pnvm_len) == 0) {
            sc->pnvm_dma = iwl_os_dma_alloc(sc, pl, &sc->pnvm_phys);
            if (sc->pnvm_dma) { memcpy(sc->pnvm_dma, p, pl); sc->pnvm_len = pl; }
        } else ILOG("%s has no data for this card (SKU %08x %08x %08x)\n", sc->cfg->pnvm, sc->sku_id[0], sc->sku_id[1], sc->sku_id[2]);
        if (tmp) kfree(tmp);
    }
    if (sc->pnvm_dma) {
        sc->scratch->ctrl.pnvm_cfg.pnvm_base_addr = sc->pnvm_phys;
        sc->scratch->ctrl.pnvm_cfg.pnvm_size = sc->pnvm_len;
    }
    sc->pnvm_done = 0;
    if (!iwl_nic_lock(sc)) return -1;
    u32 a = UREG_DOORBELL_TO_ISR6 + sc->umac_prph_offset;
    iwl_write_prph(sc, a, iwl_read_prph(sc, a) | UREG_DOORBELL_PNVM);
    iwl_nic_unlock(sc);
    if (iwl_wait(sc, &sc->pnvm_done, 2000) < 0) { ILOG("the firmware did not confirm the PNVM step\n"); return -1; }
    return 0;
}

static int read_nvm(iwl_softc *sc)
{
    static u8 resp[sizeof(nvm_get_info_rsp)];
    u32 zero = 0;
    wifi_caps *c = &sc->wd.caps;
    int n = iwl_cmd(sc, CMD_NVM_GET_INFO, &zero, 4, resp, sizeof resp);
    if (n < 20) { ILOG("NVM_GET_INFO failed (%d)\n", n); return -1; }
    const nvm_get_info_rsp *r = (const nvm_get_info_rsp *)resp;
    sc->sku = r->mac_sku_flags;
    sc->tx_chains = r->phy.tx_chains; sc->rx_chains = r->phy.rx_chains;
    sc->valid_tx = (sc->fw.phy_config >> 16) & 0xF; sc->valid_rx = (sc->fw.phy_config >> 20) & 0xF;
    if (sc->tx_chains) sc->valid_tx &= sc->tx_chains;
    if (sc->rx_chains) sc->valid_rx &= sc->rx_chains;
    if (!sc->valid_tx) sc->valid_tx = 1;
    if (!sc->valid_rx) sc->valid_rx = 1;
    /* MAC address: the strap registers, else the OTP ones */
    for (int k = 0; k < 2; k++) {
        u32 a0 = iwl_rd(sc, sc->cfg->mac_addr_csr + (k ? 0 : 8)), a1 = iwl_rd(sc, sc->cfg->mac_addr_csr + (k ? 4 : 12));
        u8 m[6] = { (u8)(a0 >> 24), (u8)(a0 >> 16), (u8)(a0 >> 8), (u8)a0, (u8)(a1 >> 8), (u8)a1 };
        int zero_ = !(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]), ones = (m[0] & m[1] & m[2] & m[3] & m[4] & m[5]) == 0xFF;
        if (!zero_ && !ones && !(m[0] & 1)) { memcpy(sc->nvm_mac, m, 6); break; }
    }
    if (!(sc->nvm_mac[0] | sc->nvm_mac[1] | sc->nvm_mac[2] | sc->nvm_mac[3] | sc->nvm_mac[4] | sc->nvm_mac[5])) {
        ILOG("no valid MAC address in the card (CSR %03x..): making one up\n", sc->cfg->mac_addr_csr);
        wifi_random(sc->nvm_mac, 6);
        sc->nvm_mac[0] = (u8)((sc->nvm_mac[0] & 0xFE) | 2);
    }
    memcpy(sc->wd.mac, sc->nvm_mac, 6);
    /* channels: the newer answer has 32-bit flags for 110 channels, the older 16-bit ones for 51 */
    memset(c, 0, sizeof *c);
    int v4 = n >= (int)sizeof *r;
    const u8 *prof = (const u8 *)&r->regulatory + (v4 ? 8 : 4);
    for (unsigned i = 0; i < sizeof nvm_channels && c->n_chans < WIFI_MAX_CHANNELS; i++) {
        u32 fl = v4 ? le32(prof + 4 * i) : le16(prof + 2 * i);
        int band = nvm_channels[i] > 14;
        if ((int)(prof - resp) + (int)(v4 ? 4 : 2) * ((int)i + 1) > n) break;
        if (!(fl & NVM_CHAN_VALID)) continue;
        if (band && !(sc->sku & NVM_SKU_BAND_52)) continue;
        c->chans[c->n_chans].chan = nvm_channels[i]; c->chans[c->n_chans].band = (u8)band;
        c->chans[c->n_chans].flags = (fl & NVM_CHAN_ACTIVE) && !(fl & NVM_CHAN_RADAR) ? 0 : WIFI_CHAN_PASSIVE;
        c->n_chans++;
        c->bands |= (u8)(1 << band);
    }
    c->streams = (sc->valid_rx & 3) == 3 ? 2 : 1;
    c->ht = (sc->sku & NVM_SKU_11N) != 0;
    c->ht_cap = 0x000C | 0x0020;                           /* no SM power save, short GI at 20 MHz; 20 MHz only */
    c->ht_ampdu = 0x17;                                    /* 64 KB, 4 us density (we decline block-ack sessions anyway) */
    c->ht_mcs[0] = 0xFF;
    if (c->streams > 1) c->ht_mcs[1] = 0xFF;
    c->vht = (sc->sku & NVM_SKU_11AC) != 0; c->he = (sc->sku & NVM_SKU_11AX) != 0;
    ILOG("NVM: MAC %02x:%02x:%02x:%02x:%02x:%02x, %s%s%s%s, antennas TX %x RX %x, %d channels%s\n", sc->nvm_mac[0], sc->nvm_mac[1], sc->nvm_mac[2],
         sc->nvm_mac[3], sc->nvm_mac[4], sc->nvm_mac[5], c->bands & 1 ? "2.4 GHz " : "", c->bands & 2 ? "5 GHz " : "", c->ht ? "11n " : "", c->he ? "11ax" : c->vht ? "11ac" : "",
         sc->valid_tx, sc->valid_rx, c->n_chans, r->regulatory.lar_enabled ? ", location-aware regulatory" : "");
    return r->regulatory.lar_enabled ? 1 : 0;
}

#define STEP(what, call) do { int r_ = (call); if (r_ < 0) { ILOG("start-up step failed: %s\n", what); return -1; } } while (0)

int iwl_mvm_up(iwl_softc *sc)
{
    u32 st;
    if (load_firmware(sc) < 0) return -1;
    if (iwl_trans_start(sc) < 0) return -1;
    int nv = iwl_fw_notif_ver(&sc->fw, CMD_TX);
    sc->rate_v2 = nv != CMD_VER_UNKNOWN && nv > 6;
    sc->tx_gen3_cmd = sc->rx_v3 = sc->cfg->gen3;
    if (sc->cfg->gen3) STEP("PNVM", load_pnvm(sc));
    u32 init_flags = 1u << 1;                              /* the NVM is read by the firmware itself */
    STEP("INIT_EXTENDED_CFG", iwl_cmd(sc, CMD_INIT_EXTENDED_CFG, &init_flags, 4, NULL, 0));
    u32 zero = 0;
    STEP("NVM_ACCESS_COMPLETE", iwl_cmd(sc, CMD_NVM_ACCESS_COMPLETE, &zero, 4, NULL, 0));
    if (iwl_wait(sc, &sc->init_complete, 2000) < 0) { ILOG("no INIT_COMPLETE from the firmware\n"); if (!sc->fw_error) iwl_dump_error(sc); return -1; }
    int lar = read_nvm(sc);
    if (lar < 0) return -1;
    u32 ant = sc->valid_tx;
    STEP("TX antenna configuration", iwl_cmd(sc, CMD_TX_ANT_CONFIGURATION, &ant, 4, NULL, 0));
    u32 bt[2] = { 1 /* Bluetooth coexistence: "NW" mode */, 0 };
    STEP("Bluetooth coexistence", iwl_cmd(sc, CMD_BT_CONFIG, bt, 8, NULL, 0));
    if (iwl_fw_capa(&sc->fw, 37)) {                        /* SoC latency */
        u32 soc[2] = { sc->cfg->cnvi ? 0u : 1u /* discrete card */, 0 };
        STEP("SoC configuration", iwl_cmd(sc, CMD_SOC_CONFIGURATION, soc, 8, NULL, 0));
    }
    if (iwl_fw_capa(&sc->fw, CAPA_DQA)) { u32 q = 0; STEP("DQA enable", iwl_cmd(sc, CMD_DQA_ENABLE, &q, 4, NULL, 0)); }
    u16 pw[2] = { 1 /* power save allowed */, 0 };
    STEP("device power", iwl_cmd(sc, CMD_POWER_TABLE, pw, 4, NULL, 0));
    if (lar) {
        struct { u16 mcc; u8 source_id, rsvd; u32 key, rsvd2[5]; } PK mcc = { 'Z' << 8 | 'Z', 0x10, 0, 0, { 0 } };
        STEP("regulatory domain (MCC)", iwl_cmd(sc, CMD_MCC_UPDATE, &mcc, sizeof mcc, NULL, 0));
    }
    scan_config sc_cfg = { 0, 0, 0xFF, 0, sc->valid_tx, sc->valid_rx };
    STEP("scan configuration", iwl_cmd(sc, WIDE(GRP_LONG, CMD_SCAN_CFG), &sc_cfg, sizeof sc_cfg, NULL, 0));
    u32 bf[15] = { 0 };                                    /* beacon filtering off: every beacon of our AP reaches the stack */
    STEP("beacon filter", iwl_cmd_status(sc, CMD_BEACON_FILTERING, bf, sizeof bf, &st));
    return 0;
}

/* ---- scanning -------------------------------------------------------------------------------- */
static int put_band_ies(iwl_softc *sc, u8 *p, int band)
{
    static const u8 r24[] = { IE_RATES, 8, 0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24, IE_XRATES, 4, 0x30, 0x48, 0x60, 0x6C };
    static const u8 r5[] = { IE_RATES, 8, 0x8C, 0x12, 0x98, 0x24, 0xB0, 0x48, 0x60, 0x6C };
    int n = band ? (int)sizeof r5 : (int)sizeof r24;
    memcpy(p, band ? r5 : r24, (size_t)n);
    if (sc->wd.caps.ht) {
        p[n++] = IE_HT_CAP; p[n++] = 26;
        memset(p + n, 0, 26);
        wle16(p + n, sc->wd.caps.ht_cap); p[n + 2] = sc->wd.caps.ht_ampdu; memcpy(p + n + 3, sc->wd.caps.ht_mcs, 16);
        n += 26;
    }
    return n;
}

static int op_scan(wifi_dev *d, const wifi_scan_req *req)
{
    iwl_softc *sc = d->drv;
    int ver = iwl_fw_cmd_ver(&sc->fw, CMD_SCAN_REQ_UMAC);
    /* Versions 14 to 17 share one layout for what we use (2.4 / 5 GHz channels, one probe template); 17 moved the
     * band of a channel into its flags. 15 is what the real 22000-family files we could look at announce
     * (iwlwifi-cc-a0-72..77, QuZ-a0-hr-b0-72..77, ty/so-a0-gf-a0-72..79: checked with tests/net/wifi/fwinfo);
     * that 15 and 16 take the version-14 bytes unchanged is our understanding, not something a card confirmed. */
    if (ver < 14 || ver > 17) { ILOG("scan request version %d of this firmware is not supported by the driver (14 to 17 are)\n", ver); return -1; }
    if (sc->scan_running) return 0;
    static scan_req_umac c;
    memset(&c, 0, sizeof c);
    int active = !req->passive, nssid = active ? (req->n_ssids ? req->n_ssids : 1) : 0;
    c.uid = 0;
    c.ooc_priority = SCAN_PRIORITY_EXT_6;
    c.general.flags = (u16)(SCAN_GEN_ADAPTIVE_DWELL | (active ? 0 : SCAN_GEN_FORCE_PASSIVE));
    c.general.active_dwell[0] = c.general.active_dwell[1] = 10;
    c.general.passive_dwell[0] = c.general.passive_dwell[1] = 110;
    c.general.adwell_default_2g = 2; c.general.adwell_default_5g = 8; c.general.adwell_default_social_chn = 10;
    c.general.adwell_max_budget = 300;
    c.general.scan_priority = SCAN_PRIORITY_EXT_6;
    if (sc->assoc) { c.general.max_out_of_time[0] = c.general.max_out_of_time[1] = 120; c.general.suspend_time[0] = c.general.suspend_time[1] = 120; }
    c.channels.flags = SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER;
    int max = sc->fw.n_scan_channels && sc->fw.n_scan_channels < 67 ? (int)sc->fw.n_scan_channels : 67, n = 0;
    /* req->chans: the device's channels with the stack's regulatory decision of this moment (passive or not) */
    const wifi_chan *list = req->n_chans ? req->chans : d->caps.chans;
    for (int i = 0, cnt = req->n_chans ? req->n_chans : d->caps.n_chans; i < cnt && n < max; i++) {
        const wifi_chan *ch = &list[i];
        c.channels.ch[n].flags = (ch->flags & WIFI_CHAN_PASSIVE) ? 0 : (1u << nssid) - 1;      /* which of the SSIDs below to probe for */
        c.channels.ch[n].channel_num = ch->chan;
        if (ver >= 17) c.channels.ch[n].flags |= (u32)(ch->band ? PHY_BAND_5 : PHY_BAND_24) << 30;   /* v17: the band moved into the flags */
        else c.channels.ch[n].band = ch->band ? PHY_BAND_5 : PHY_BAND_24;
        c.channels.ch[n].iter_count = 1;
        n++;
    }
    c.channels.count = (u8)n;
    c.periodic.schedule[0].iter_count = 1;
    /* probe request template: header + empty SSID element, then the elements for each band */
    scan_probe_req *pr = &c.probe.preq;
    static const u8 bc[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    int o = wifi_build_hdr(pr->buf, FC_PROBE_REQ, bc, d->mac, bc, 0);
    pr->buf[o++] = IE_SSID; pr->buf[o++] = 0;
    pr->mac_header.offset = 0; pr->mac_header.len = (u16)o;
    for (int b = 0; b < 2; b++) { int l = put_band_ies(sc, pr->buf + o, b); pr->band_data[b].offset = (u16)o; pr->band_data[b].len = (u16)l; o += l; }
    pr->common_data.offset = (u16)o; pr->common_data.len = 0;
    for (int i = 0; i < nssid && i < 20; i++) {
        c.probe.direct_scan[i].id = IE_SSID;
        if (i < req->n_ssids) { c.probe.direct_scan[i].len = req->ssids[i].len; memcpy(c.probe.direct_scan[i].ssid, req->ssids[i].ssid, req->ssids[i].len); }
    }
    u32 st = 0;
    sc->scan_running = 1;
    if (iwl_cmd_status(sc, WIDE(GRP_LONG, CMD_SCAN_REQ_UMAC), &c, sizeof c, &st) < 0 || st) {
        ILOG("the firmware did not start the scan (status %u)\n", st);
        sc->scan_running = 0;
        return -1;
    }
    return 0;
}

/* ---- contexts ----------------------------------------------------------------------------------- */
static int phy_ctx(iwl_softc *sc, int action, int chains)
{
    int ver = iwl_fw_cmd_ver(&sc->fw, CMD_PHY_CONTEXT);
    u32 st = 0, rxchain = sc->valid_rx << 1 | (u32)chains << 10 | (u32)chains << 12;
    int r;
    if (ver != 3 && ver != 4) { ILOG("PHY context command version %d of this firmware is not supported by the driver (3 and 4 are)\n", ver); return -1; }
    if (ver == 4) rxchain = 0;                             /* version 4: the chains are set by the RLC command or left to the firmware */
    if (iwl_fw_capa(&sc->fw, CAPA_ULTRA_HB)) {
        phy_ctx_cmd_uhb c = { 0, (u32)action, { (u32)sc->chan, (u8)(sc->band ? PHY_BAND_5 : PHY_BAND_24), 0, 0, 0 }, 0, rxchain, 0, 0 };
        r = iwl_cmd_status(sc, CMD_PHY_CONTEXT, &c, sizeof c, &st);
    } else {
        phy_ctx_cmd c = { 0, (u32)action, { (u8)(sc->band ? PHY_BAND_5 : PHY_BAND_24), (u8)sc->chan, 0, 0 }, 0, rxchain, 0, 0 };
        r = iwl_cmd_status(sc, CMD_PHY_CONTEXT, &c, sizeof c, &st);
    }
    if (r < 0 || st) { ILOG("PHY context %s failed (status %u)\n", action == CTXT_ADD ? "add" : action == CTXT_MODIFY ? "modify" : "remove", st); return -1; }
    if (action != CTXT_REMOVE && iwl_fw_cmd_ver(&sc->fw, CMD_RLC_CONFIG) == 2) {
        rlc_config_cmd rc;
        memset(&rc, 0, sizeof rc);
        rc.rx_chain_info = sc->valid_rx << 1 | (u32)chains << 10 | (u32)chains << 12;
        if (iwl_cmd(sc, CMD_RLC_CONFIG, &rc, sizeof rc, NULL, 0) < 0) return -1;
    }
    return 0;
}

static int mac_ctx(iwl_softc *sc, int action, const wifi_bss *b, int assoc, u16 aid)
{
    mac_ctx_cmd c;
    u32 st = 0;
    memset(&c, 0, sizeof c);
    c.action = (u32)action;
    if (action != CTXT_REMOVE) {
        static const u8 ecwmin[4] = { 4, 4, 3, 2 }, ecwmax[4] = { 10, 10, 4, 3 }, aifsn[4] = { 3, 7, 2, 2 };
        static const u16 txop[4] = { 0, 0, 94, 47 };
        static const u8 fifo[4] = { 1, 0, 2, 3 };          /* BE, BK, VI, VO -> the firmware's FIFO numbers */
        c.mac_type = MAC_TYPE_BSS_STA;
        memcpy(c.node_addr, sc->wd.mac, 6);
        memcpy(c.bssid_addr, b->bssid, 6);
        c.cck_rates = b->band ? 0 : 0x0F;                  /* rates control frames may be answered at */
        c.ofdm_rates = 0x15;                               /* 6, 12, 24 Mb/s */
        if (b->capab & CAP_SHORT_PREAMBLE) c.cck_short_preamble = 1u << 5;
        if (b->band || (b->capab & CAP_SHORT_SLOT)) c.short_slot = 1u << 4;
        if (b->erp & 2) c.protection_flags |= 1u << 3;     /* 802.11g protection in use */
        for (int i = 0; i < 4; i++) {
            ac_qos *q = &c.ac[fifo[i]];
            q->cw_min = (u16)((1 << ecwmin[i]) - 1); q->cw_max = (u16)((1 << ecwmax[i]) - 1);
            q->aifsn = aifsn[i]; q->fifos_mask = (u8)(1 << fifo[i]); q->edca_txop = (u16)(txop[i] * 32);
        }
        if (b->wmm) c.qos_flags |= 1;
        if (b->ht && sc->wd.caps.ht) c.qos_flags |= 2;
        c.filter_flags = MAC_FILTER_ACCEPT_GRP | MAC_FILTER_IN_BEACON;
        c.sta.is_assoc = (u32)assoc;
        if (assoc) {
            u32 bi = b->beacon_int ? b->beacon_int : 100, dp = b->dtim_period ? b->dtim_period : 1;
            c.sta.dtim_time = b->rx_dev_time + bi * 1024;
            c.sta.dtim_tsf = b->tsf + (u64)bi * 1024;
            c.sta.assoc_beacon_arrive_time = b->rx_dev_time;
            c.sta.bi = bi;
            c.sta.dtim_interval = bi * dp;
            c.sta.listen_interval = 10;
            c.sta.assoc_id = aid;
        }
    }
    if (iwl_cmd_status(sc, CMD_MAC_CONTEXT, &c, sizeof c, &st) < 0 || st) { ILOG("MAC context action %d failed (status %u)\n", action, st); return -1; }
    return 0;
}

static int binding(iwl_softc *sc, int action)
{
    binding_cmd c = { 0, (u32)action, { 0, 0xFFFFFFFF, 0xFFFFFFFF }, 0, 0 };
    u32 st = 0;
    if (iwl_fw_capa(&sc->fw, 40) && sc->band) c.lmac_id = 1;                  /* two-radio (CDB) cards: 5 GHz is LMAC 1 */
    if (iwl_cmd_status(sc, CMD_BINDING, &c, sizeof c, &st) < 0 || st) { ILOG("binding action %d failed (status %u)\n", action, st); return -1; }
    return 0;
}

static int add_sta(iwl_softc *sc, const wifi_bss *b, int update)
{
    add_sta_cmd c;
    u32 st = 0;
    memset(&c, 0, sizeof c);
    c.add_modify = (u8)update;
    memcpy(c.addr, b->bssid, 6);
    c.sta_id = 0;
    c.station_type = 0;                                    /* a link (the AP) */
    c.station_flags_msk = STA_FLG_FAT_EN_MSK | STA_FLG_MIMO_EN_MSK;
    if (update && b->ht && sc->wd.caps.ht && sc->wd.caps.streams > 1 && b->nss > 1) c.station_flags |= STA_FLG_MIMO_EN_MIMO2;
    if (iwl_cmd_status(sc, CMD_ADD_STA, &c, sizeof c, &st) < 0 || (st & 0xFF) != 1) { ILOG("ADD_STA (%s) failed (status %u)\n", update ? "modify" : "add", st); return -1; }
    return 0;
}

static int tlc_config(iwl_softc *sc, const wifi_bss *b)
{
    extern int wifi_ht_mode;
    int ver = iwl_fw_cmd_ver(&sc->fw, CMD_TLC_MNG_CONFIG);
    int ht = wifi_ht_mode && b->ht && sc->wd.caps.ht && (b->sec == WIFI_SEC_OPEN || (b->pairwise & (1u << CIPHER_CCMP)));
    u16 legacy = b->band ? 0x0FF0 : 0x0FFF, m1 = ht ? b->ht_mcs[0] : 0, m2 = ht && sc->wd.caps.streams > 1 ? b->ht_mcs[1] : 0;
    u8 chains = (u8)sc->valid_tx, sgi = (u8)(ht && (b->ht_cap & 0x20) ? 1 : 0);
    if (ver == 3) {
        tlc_config_v3 c;
        memset(&c, 0, sizeof c);
        c.mode = (u8)(ht ? 1 : 0); c.chains = chains; c.non_ht_rates = legacy; c.ht_rates[0][0] = m1; c.ht_rates[1][0] = m2;
        c.max_mpdu_len = 3839; c.sgi_ch_width_supp = sgi;
        return iwl_cmd(sc, CMD_TLC_MNG_CONFIG, &c, sizeof c, NULL, 0) < 0 ? -1 : 0;
    }
    if (ver == 4) {
        tlc_config_v4 c;
        memset(&c, 0, sizeof c);
        c.mode = (u8)(ht ? 1 : 0); c.chains = chains; c.non_ht_rates = legacy; c.ht_rates[0][0] = m1; c.ht_rates[1][0] = m2;
        c.max_mpdu_len = 3839; c.sgi_ch_width_supp = sgi;
        return iwl_cmd(sc, CMD_TLC_MNG_CONFIG, &c, sizeof c, NULL, 0) < 0 ? -1 : 0;
    }
    ILOG("rate control (TLC) command version %d of this firmware is not supported by the driver (3 and 4 are): frames go out at the lowest rate\n", ver);
    return 0;
}

static int mac_power(iwl_softc *sc, int save)
{
    mac_power_cmd c;
    memset(&c, 0, sizeof c);
    c.keep_alive_seconds = 25;
    if (save) { c.flags = 1 | 2; c.rx_data_timeout = c.tx_data_timeout = 100 * 1000; }
    return iwl_cmd(sc, CMD_MAC_PM_POWER_TABLE, &c, sizeof c, NULL, 0) < 0 ? -1 : 0;
}

static void teardown(iwl_softc *sc)
{
    u32 st;
    sc->txq_frames_ready = 0;
    sc->assoc = 0;
    if (sc->fw_error || sc->dead) return;
    if (sc->sta_active) { rm_sta_cmd c = { 0, { 0 } }; iwl_cmd_status(sc, CMD_REMOVE_STA, &c, sizeof c, &st); sc->sta_active = 0; }
    if (sc->binding_active) { binding(sc, CTXT_REMOVE); sc->binding_active = 0; }
    if (sc->mac_active) { mac_ctx(sc, CTXT_REMOVE, NULL, 0, 0); sc->mac_active = 0; }
    if (sc->phy_active) { phy_ctx(sc, CTXT_REMOVE, 1); sc->phy_active = 0; }
}

static int op_join(wifi_dev *d, const wifi_bss *b)
{
    iwl_softc *sc = d->drv;
    if (sc->rfkill) { ILOG("cannot join: the radio is switched off (RF-kill)\n"); return -1; }
    teardown(sc);
    sc->chan = b->channel; sc->band = b->band;
    memcpy(sc->bssid, b->bssid, 6);
    if (phy_ctx(sc, CTXT_ADD, 1) < 0) return -1;
    sc->phy_active = 1;
    if (mac_ctx(sc, CTXT_ADD, b, 0, 0) < 0) goto fail;
    sc->mac_active = 1;
    if (binding(sc, CTXT_ADD) < 0) goto fail;
    sc->binding_active = 1;
    if (add_sta(sc, b, 0) < 0) goto fail;
    sc->sta_active = 1;
    if (iwl_txq_enable(sc, 0, 15) < 0) goto fail;
    if (iwl_fw_capa(&sc->fw, CAPA_SESSION_PROT)) {
        /* ask the firmware to stay on this channel while we authenticate and associate */
        session_prot_cmd sp = { 0, CTXT_ADD, 0 /* for association */, (u32)(b->beacon_int ? b->beacon_int * 9 : 900), 1, 1 };
        sc->session_prot_started = 0;
        if (iwl_cmd(sc, CMD_SESSION_PROTECTION, &sp, sizeof sp, NULL, 0) < 0) goto fail;
        if (iwl_wait(sc, &sc->session_prot_started, 500) < 0 && !sc->fw_error) IDBG("no session protection start notification (going on)\n");
        if (sc->fw_error) goto fail;
    } else ILOG("note: this firmware has no session protection command; authentication may be unreliable\n");
    return 0;
fail:
    teardown(sc);
    return -1;
}

static int op_set_assoc(wifi_dev *d, const wifi_bss *b, int assoc, u16 aid)
{
    iwl_softc *sc = d->drv;
    if (!assoc) { teardown(sc); return 0; }
    int chains = sc->wd.caps.streams > 1 && b->ht && b->nss > 1 ? 2 : 1;
    if (phy_ctx(sc, CTXT_MODIFY, chains) < 0) return -1;
    if (add_sta(sc, b, 1) < 0) return -1;
    if (mac_ctx(sc, CTXT_MODIFY, b, 1, aid) < 0) return -1;
    mcast_filter_cmd mf = { 1, 0, 0, 1, { 0 }, { 0 } };
    memcpy(mf.bssid, b->bssid, 6);
    if (iwl_cmd(sc, CMD_MCAST_FILTER, &mf, sizeof mf, NULL, 0) < 0) return -1;
    if (!iwl_fw_capa(&sc->fw, CAPA_DYNAMIC_QUOTA)) {
        time_quota_cmd q;
        memset(&q, 0, sizeof q);
        q.q[0].quota = 128;
        for (int i = 1; i < 4; i++) q.q[i].id_and_color = 0xFFFFFFFF;
        if (iwl_cmd(sc, CMD_TIME_QUOTA, &q, sizeof q, NULL, 0) < 0) return -1;
    }
    if (mac_power(sc, d->ps_wanted) < 0) return -1;
    if (tlc_config(sc, b) < 0) return -1;
    sc->assoc = 1;
    return 0;
}

static int op_leave(wifi_dev *d) { teardown(d->drv); return 0; }
static int op_tx(wifi_dev *d, const u8 *f, int len, u32 flags) { return iwl_tx_frame(d->drv, f, len, flags); }
static int op_power_save(wifi_dev *d, int on) { iwl_softc *sc = d->drv; return sc->assoc && mac_power(sc, on) == 0 ? 1 : 0; }

static void op_service(wifi_dev *d)
{
    iwl_softc *sc = d->drv;
    iwl_trans_service(sc);
    /* a stopped firmware: start it again, and tell the stack the link is gone */
    if (sc->fw_error && !sc->dead && sc->started) {
        if (sc->restarts++ < 5) {
            ILOG("restarting the firmware (attempt %d)\n", sc->restarts);
            iwl_trans_stop(sc);
            sc->scan_running = 0; sc->defer_head = sc->defer_tail = 0;
            if (iwl_mvm_up(sc) == 0) ILOG("the firmware runs again\n");
            else { ILOG("restart failed\n"); sc->started = 0; }
        } else { ILOG("too many firmware errors: the card stays off\n"); iwl_trans_stop(sc); sc->dead = 1; }
        if (d->scanning) wifi_scan_done(d);
        wifi_beacon_loss(d, 100);
        return;
    }
    while (sc->defer_tail != sc->defer_head) {
        int i = sc->defer_tail;
        wifi_rxinfo ri = { sc->defer[i].rssi, sc->defer[i].chan, (u8)(sc->defer[i].chan > 14), 0, sc->defer[i].time };
        sc->defer_tail = (i + 1) % 64;
        wifi_rx(d, sc->defer_buf + (size_t)i * 4096, sc->defer[i].len, &ri);
    }
    if (sc->ev_scan_done) { sc->ev_scan_done = 0; wifi_scan_done(d); }
    if (sc->ev_beacon_loss) { int m = sc->ev_beacon_loss; sc->ev_beacon_loss = 0; wifi_beacon_loss(d, m); }
}

static void op_dump(wifi_dev *d)
{
    iwl_softc *sc = d->drv;
    ILOG("%s (PCI %04x), firmware %s \"%s\"\n", sc->cfg->name, sc->cfg->device, sc->fw.name, sc->fw.version);
    ILOG("state: %s%s%s, interrupts %s (%u), %d commands, frames: %u sent (%u confirmed, %u failed), %u received, %u bad, %d restarts\n",
         sc->alive ? "firmware alive" : "firmware not running", sc->rfkill ? ", RF-kill" : "", sc->assoc ? ", associated" : "",
         sc->irq_mode ? "MSI/INTx" : "polled", sc->intr_count, sc->cmds_sent, sc->tx_frames, sc->tx_done, sc->tx_failed, sc->rx_frames, sc->rx_crc_err, sc->restarts);
    ILOG("command versions: scan %d, PHY context %d, TLC %d, queue config %d; rate format v%d; capabilities %08x %08x %08x %08x\n",
         iwl_fw_cmd_ver(&sc->fw, CMD_SCAN_REQ_UMAC), iwl_fw_cmd_ver(&sc->fw, CMD_PHY_CONTEXT), iwl_fw_cmd_ver(&sc->fw, CMD_TLC_MNG_CONFIG),
         iwl_fw_cmd_ver(&sc->fw, CMD_SCD_QUEUE_CONFIG), sc->rate_v2 ? 2 : 1, sc->fw.capa[0], sc->fw.capa[1], sc->fw.capa[2], sc->fw.capa[3]);
    iwl_dump_error(sc);
}

const wifi_ops iwl_wifi_ops = { op_scan, NULL, op_join, op_set_assoc, op_leave, op_tx, NULL, op_power_save, op_service, op_dump,
                                 NULL /* ampdu_rx: no block ack sessions with this driver yet - the stack declines ADDBA */ };

int iwl_attach(iwl_softc *sc)
{
    u64 phys;
    sc->wd.ops = &iwl_wifi_ops;
    sc->wd.drv = sc;
    sc->wd.name = sc->cfg->name;
    sc->cmd_wait_idx = -1;
    sc->defer_buf = iwl_os_dma_alloc(sc, 64 * 4096, &phys);
    if (!sc->defer_buf) return -1;
    if (iwl_mvm_up(sc) < 0) {
        if (sc->started) iwl_trans_stop(sc);
        return -1;
    }
    ILOG("%s ready\n", sc->cfg->name);
    return wifi_attach(&sc->wd);
}
