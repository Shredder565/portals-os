/*
 * iwlsim.c - a simulated Intel AX200 / AX201 / AX210 card for the host
 * tests: the register file (CSR, periphery, memory window), the boot ROM's
 * side of the "context info" hand-over, and a small model of the MVM
 * firmware: it checks every host command (group, id, length for the command
 * version it claims in its TLV file, order), answers, scans, keeps
 * PHY/MAC/binding/station contexts, takes frames from the TX queue (TFDs)
 * and puts received frames and notifications on the RX ring. Behind it is
 * the same simulated radio (air.h) as behind the fake driver, so the real
 * Intel driver (core/drivers/net/wifi/iwl) runs end to end against
 * simap.py's access points.
 *
 * IMPORTANT: this model was written from the same understanding of the
 * hardware as the driver. It proves that the driver is consistent with that
 * understanding (and catches regressions); it cannot prove that the
 * understanding matches real silicon and Intel's real firmware.
 *
 * A violation of the protocol makes the "firmware" assert like the real
 * one: error table filled, SW_ERR interrupt. Every violation is also
 * counted (sim_errors) and the tests require the count to stay zero.
 */
#include <stdarg.h>
#include "air.h"
#include "../../../drivers/net/wifi/iwl/iwl.h"

extern u64 host_now;
extern void (*host_pump)(void);

typedef struct {
    const char *name; u16 device; int gen3; const char *fwname, *pnvmname;
    int scan_ver, phy_ver, tlc_ver, queue_ver, tx_notif_ver, alive_len, uhb, rlc, dynamic_quota;
    u32 hw_rev;
} profile;
static const profile profiles[] = {
    { "ax200", 0x2723, 0, "iwlwifi-cc-a0-72.ucode", NULL, 14, 3, 3, 0, 6, 116, 0, 0, 0, 0x00000340 },
    { "ax201", 0xA0F0, 0, "iwlwifi-QuZ-a0-hr-b0-77.ucode", NULL, 15, 4, 4, 3, 7, 128, 0, 0, 1, 0x00000354 },   /* the versions the real -77 file announces */
    { "ax210", 0x2725, 1, "iwlwifi-ty-a0-gf-a0-77.ucode", "iwlwifi-ty-a0-gf-a0.pnvm", 17, 4, 4, 3, 8, 144, 1, 1, 1, 0x00000420 },
};

static struct {
    const profile *p;
    iwl_softc sc;
    /* files */
    u8 *fw; u32 fw_len; u8 *pnvm; u32 pnvm_len;
    struct { const u8 *d; u32 len; int part; } sec[16]; int n_sec;
    u8 iml[300]; u8 pnvm_want[600]; u32 pnvm_want_len;
    /* registers */
    u32 hw_if, gp, reset, inta, int_mask, fh_int, prph_waddr, prph_raddr, mem_raddr, chick, doorbell;
    u64 ctxt_ba, ctxt3_addr, iml_addr; u32 iml_size;
    u8 mac[6];
    /* device state */
    int booted, alive_at, alive_sent, init1, init_done, nic_lock_violations;
    void *rx_free, *rx_used, *rx_stat; tfh_tfd *cmdq; prph_scratch *scratch;
    u32 rx_wr, rx_widx; int rx_enabled;
    u32 cmd_rd;
    tfh_tfd *txq; u16 *txq_bc; u32 tx_rd; int txq_on;
    int phy, mac_ctx, bind, sta, assoc, chan, band, ps; u8 bssid[6];
    int scanning; u64 session_at, pnvm_at;
    u32 errtbl[2][24]; int asserted;
    /* packets waiting for an RX buffer */
    struct { u16 len; u8 d[4200]; } *pend; int pend_head, pend_tail;
    int errors, crash_next_cmd;
} S;
#define PEND 256
int sim_errors(void) { return S.errors; }

static void sim_err(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    printf("SIM-ERROR: "); vprintf(fmt, ap); printf("\n");
    va_end(ap);
    S.errors++;
}
static void fw_assert(u32 id, u32 d1, u32 d2, const char *why)
{
    if (S.asserted) return;
    printf("[sim] firmware assert %08x: %s\n", id, why);
    S.asserted = 1;
    memset(S.errtbl, 0, sizeof S.errtbl);
    S.errtbl[0][0] = 1; S.errtbl[0][1] = id; S.errtbl[0][7] = d1; S.errtbl[0][8] = d2;
    S.errtbl[1][0] = 1; S.errtbl[1][1] = id; S.errtbl[1][6] = d1; S.errtbl[1][7] = d2;
    S.inta |= INT_SW_ERR;
    S.booted = 0;
}
static void proto_err(u32 d1, u32 d2, const char *why) { sim_err("%s (command %03x, %u)", why, d1, d2); fw_assert(0x34, d1, d2, why); }

/* ---- the firmware and PNVM files --------------------------------------------------------- */
static u32 put_tlv(u8 *f, u32 o, u32 type, const void *d, u32 len)
{
    wle32(f + o, type); wle32(f + o + 4, len);
    if (len) memcpy(f + o + 8, d, len);
    return o + 8 + ((len + 3) & ~3u);
}
static u32 rnd_state = 0xC0FFEE;
static u8 rnd8(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return (u8)(rnd_state >> 24); }

static void make_files(void)
{
    const profile *p = S.p;
    u8 *f = calloc(1, 200000), *t = malloc(40000);
    u32 o = 0;
    wle32(f + 4, FW_MAGIC);
    snprintf((char *)f + 8, 64, "sim %s API %d.sim", p->name, p->gen3 ? 77 : 72);
    wle32(f + 72, 0x48000000);
    o = 88;
    u32 capa0[2] = { 0, 1u << CAPA_UMAC_SCAN | 1u << CAPA_DQA }, capa1[2] = { 1, 1u << (CAPA_TLC_OFFLOAD - 32) | 1u << (CAPA_SESSION_PROT - 32) | 1u << (37 - 32) };
    if (p->dynamic_quota) capa1[1] |= 1u << (CAPA_DYNAMIC_QUOTA - 32);
    if (p->uhb) capa1[1] |= 1u << (CAPA_ULTRA_HB - 32);
    o = put_tlv(f, o, TLV_CAPABILITIES, capa0, 8);
    o = put_tlv(f, o, TLV_CAPABILITIES, capa1, 8);
    u32 api[2] = { 2, 1u << (API_SMART_FIFO_OFFLOAD - 64) };
    o = put_tlv(f, o, TLV_API_CHANGES, api, 8);
    u32 nch = 51, phy = 0x00330000 | 1 << 0 | 2 << 2 | 1 << 4;
    o = put_tlv(f, o, TLV_N_SCAN_CHANNELS, &nch, 4);
    o = put_tlv(f, o, TLV_PHY_SKU, &phy, 4);
    o = put_tlv(f, o, 9999, "unknown record: must be skipped", 31);
    u8 vers[] = { 0x0D, 1, (u8)p->scan_ver, 0, 0x08, 1, (u8)p->phy_ver, 0, 0x0F, 5, (u8)p->tlc_ver, 0, 0x17, 5, (u8)p->queue_ver, 0,
                  0x1C, 1, 9, (u8)p->tx_notif_ver, 0x08, 5, (u8)(p->rlc ? 2 : 1), 0, 0x0C, 1, 3, 0 };
    o = put_tlv(f, o, TLV_CMD_VERSIONS, vers, p->queue_ver ? sizeof vers : sizeof vers);
    u32 dbg[2] = { 0x00800000, 0 }, udbg[2] = { 0x00C00000, 0 };
    o = put_tlv(f, o, TLV_LMAC_DEBUG_ADDRS, dbg, 8);
    o = put_tlv(f, o, TLV_UMAC_DEBUG_ADDRS, udbg, 8);
    /* sections: 3 LMAC, separator, 4 UMAC, separator, 2 paging */
    static const u32 sizes[] = { 5000, 12, 9000, 0, 4096, 700, 33333, 8, 0, 4096, 2000 };
    int part = 0;
    for (unsigned i = 0; i < sizeof sizes / 4; i++) {
        u32 n = sizes[i];
        if (!n) { wle32(t, part == 0 ? SEC_SEPARATOR_CPU : SEC_SEPARATOR_PAGING); wle32(t + 4, 0); o = put_tlv(f, o, TLV_SEC_RT, t, 8); part++; continue; }
        wle32(t, 0x00400000 + i * 0x10000);
        for (u32 k = 0; k < n; k++) t[4 + k] = rnd8();
        S.sec[S.n_sec].d = f + o + 12; S.sec[S.n_sec].len = n; S.sec[S.n_sec].part = part; S.n_sec++;
        o = put_tlv(f, o, i & 1 ? TLV_SECURE_SEC_RT : TLV_SEC_RT, t, n + 4);
    }
    if (p->gen3) { for (unsigned k = 0; k < sizeof S.iml; k++) S.iml[k] = rnd8(); o = put_tlv(f, o, TLV_IML, S.iml, sizeof S.iml); }
    S.fw = f; S.fw_len = o;
    if (p->pnvmname) {
        u8 *q = calloc(1, 4000);
        u32 sku_other[3] = { 9, 9, 9 }, sku[3] = { 0x11, 0x22, 0x33 };
        u16 hw_other[2] = { 0x99, 0 }, hw[2] = { (u16)((p->hw_rev & 0xFFF0) >> 4), 0 };
        o = 0;
        o = put_tlv(q, o, TLV_PNVM_VERSION, "\x01\x00\x00\x00", 4);
        o = put_tlv(q, o, TLV_PNVM_SKU, sku_other, 12);
        o = put_tlv(q, o, TLV_HW_TYPE, hw, 4);
        memset(t, 0xEE, 104); o = put_tlv(q, o, TLV_SEC_RT, t, 104);
        o = put_tlv(q, o, TLV_PNVM_SKU, sku, 12);
        o = put_tlv(q, o, TLV_HW_TYPE, hw_other, 4);
        o = put_tlv(q, o, TLV_HW_TYPE, hw, 4);
        for (int k = 0; k < 2; k++) {
            u32 n = k ? 257 : 300;
            wle32(t, 0);
            for (u32 j = 0; j < n; j++) t[4 + j] = rnd8();
            memcpy(S.pnvm_want + S.pnvm_want_len, t + 4, n); S.pnvm_want_len += n;
            o = put_tlv(q, o, TLV_SEC_RT, t, n + 4);
        }
        o = put_tlv(q, o, TLV_PNVM_SKU, sku_other, 12);
        memset(t, 0xDD, 60); o = put_tlv(q, o, TLV_SEC_RT, t, 60);
        S.pnvm = q; S.pnvm_len = o;
    }
    free(t);
}

/* ---- the RX ring ---------------------------------------------------------------------------- */
static void queue_packet(u8 code, u8 group, u8 idx, u8 qid, const void *data, int len)
{
    int next = (S.pend_head + 1) % PEND;
    if (next == S.pend_tail) { sim_err("RX backlog overflow (the driver does not return RX buffers?)"); return; }
    u8 *d = S.pend[S.pend_head].d;
    wle32(d, (u32)(len + 4));
    d[4] = code; d[5] = group; d[6] = idx; d[7] = qid;
    if (len) memcpy(d + 8, data, (size_t)len);
    S.pend[S.pend_head].len = (u16)(len + 8);
    S.pend_head = next;
}
static void notify(u32 id, const void *data, int len) { queue_packet((u8)id, (u8)(id >> 8), 0, SEQ_RX_FRAME, data, len); }

static void flush_rx(void)
{
    while (S.rx_enabled && S.pend_tail != S.pend_head && S.rx_wr != S.rx_widx) {
        u64 addr = S.p->gen3 ? ((rx_transfer_desc *)S.rx_free)[S.rx_wr].addr : ((u64 *)S.rx_free)[S.rx_wr];
        if (!addr) { sim_err("RX free ring entry %u has no buffer", S.rx_wr); return; }
        u8 *buf = (u8 *)(uintptr_t)addr;
        u32 off = 0;
        /* older cards put several packets (64-byte aligned) into one buffer; the AX210 one per buffer */
        while (S.pend_tail != S.pend_head && off + S.pend[S.pend_tail].len <= RX_BUF) {
            memcpy(buf + off, S.pend[S.pend_tail].d, S.pend[S.pend_tail].len);
            off += (S.pend[S.pend_tail].len + 63u) & ~63u;
            S.pend_tail = (S.pend_tail + 1) % PEND;
            if (S.p->gen3 || off + 256 > RX_BUF) break;
        }
        if (off + 4 <= RX_BUF) wle32(buf + off, RX_PKT_INVALID);
        if (S.p->gen3) { rx_completion_desc *u = S.rx_used; memset(&u[S.rx_wr], 0, sizeof *u); u[S.rx_wr].rbid = (u16)S.rx_wr; }
        else ((u32 *)S.rx_used)[S.rx_wr] = S.rx_wr;
        S.rx_wr = (S.rx_wr + 1) % RX_RING;
        if (S.p->gen3) *(u16 *)S.rx_stat = (u16)S.rx_wr; else ((rb_status *)S.rx_stat)->closed_rb_num = (u16)S.rx_wr;
        S.inta |= INT_FH_RX; S.fh_int |= 1u << 16;
    }
}

/* ---- boot ---------------------------------------------------------------------------------- */
static void check_image(const ctxt_dram *dram)
{
    int n[3] = { 0, 0, 0 };
    for (int i = 0; i < S.n_sec; i++) {
        int part = S.sec[i].part;
        u64 a = part == 0 ? dram->lmac_img[n[0]] : part == 1 ? dram->umac_img[n[1]] : dram->virtual_img[n[2]];
        n[part]++;
        if (!a) { sim_err("firmware section %d (part %d) missing in the context info", i, part); return; }
        if (a & 0xFFF) sim_err("firmware section %d is not page aligned", i);
        if (memcmp((void *)(uintptr_t)a, S.sec[i].d, S.sec[i].len)) { sim_err("firmware section %d arrived damaged", i); return; }
    }
    if (dram->lmac_img[n[0]] || dram->umac_img[n[1]] || dram->virtual_img[n[2]]) sim_err("more sections in the context info than in the file");
}

static void boot(void)
{
    if (!(S.gp & GP_INIT_DONE)) { sim_err("CPU start before APM init"); return; }
    if (S.chick != UREG_CHICK_MSI_ENABLE) sim_err("interrupt mode not selected before the firmware starts (UREG_CHICK %08x)", S.chick);
    if (!S.p->gen3) {
        ctxt_info *c = (ctxt_info *)(uintptr_t)S.ctxt_ba;
        if (!c) { sim_err("no context info address"); return; }
        if (c->version.size != sizeof *c / 4 || c->version.mac_id != (u16)S.p->hw_rev) sim_err("context info: bad version block");
        if (c->control.control_flags != (CTXT_TFD_FORMAT_LONG | 9u << CTXT_RB_CB_SIZE_POS | CTXT_RB_SIZE_4K << CTXT_RB_SIZE_POS))
            sim_err("context info: control flags %08x", c->control.control_flags);
        if (c->hcmd_cfg.cmd_queue_size != 5) sim_err("context info: command queue size %d", c->hcmd_cfg.cmd_queue_size);
        S.rx_free = (void *)(uintptr_t)c->rbd_cfg.free_rbd_addr; S.rx_used = (void *)(uintptr_t)c->rbd_cfg.used_rbd_addr;
        S.rx_stat = (void *)(uintptr_t)c->rbd_cfg.status_wr_ptr; S.cmdq = (void *)(uintptr_t)c->hcmd_cfg.cmd_queue_addr;
        check_image(&c->dram);
    } else {
        ctxt_info_gen3 *c = (ctxt_info_gen3 *)(uintptr_t)S.ctxt3_addr;
        if (!c || !c->prph_scratch_base_addr) { sim_err("no context info / PRPH scratch"); return; }
        if (!(S.hw_if & CSR_AUTO_FUNC_BOOT_ENA)) sim_err("boot control: AUTO_FUNC_BOOT_ENA not set");
        if (S.iml_size != sizeof S.iml || !S.iml_addr || memcmp((void *)(uintptr_t)S.iml_addr, S.iml, sizeof S.iml)) sim_err("image loader (IML) not handed over intact");
        prph_scratch *ps = (prph_scratch *)(uintptr_t)c->prph_scratch_base_addr;
        if (c->prph_scratch_size != sizeof *ps || ps->ctrl.version.size != sizeof *ps / 4) sim_err("PRPH scratch: bad size");
        if (ps->ctrl.control.control_flags != (PRPH_SCRATCH_RB_SIZE_4K | PRPH_SCRATCH_MTR_MODE | PRPH_MTR_FORMAT_256B)) sim_err("PRPH scratch: control flags %08x", ps->ctrl.control.control_flags);
        if (c->mtr_size != 5 || c->mcr_size != 9) sim_err("context info: ring sizes %d/%d", c->mtr_size, c->mcr_size);
        S.scratch = ps;
        S.rx_free = (void *)(uintptr_t)ps->ctrl.rbd_cfg.free_rbd_addr; S.rx_used = (void *)(uintptr_t)c->mcr_base_addr;
        S.rx_stat = (void *)(uintptr_t)c->cr_head_idx_arr_base_addr; S.cmdq = (void *)(uintptr_t)c->mtr_base_addr;
        check_image(&ps->dram);
    }
    if (!S.rx_free || !S.rx_used || !S.rx_stat || !S.cmdq) { sim_err("context info: a ring address is missing"); return; }
    S.booted = 1; S.alive_at = (int)host_now + 20; S.alive_sent = 0;
    S.rx_wr = S.rx_widx = 0; S.rx_enabled = 0; S.cmd_rd = 0; S.txq_on = 0;
    S.init1 = S.init_done = S.phy = S.mac_ctx = S.bind = S.sta = S.assoc = S.scanning = S.asserted = 0;
    S.pend_head = S.pend_tail = 0;
}

static void reset_device(void)
{
    S.booted = 0; S.gp &= ~(GP_INIT_DONE | GP_MAC_CLOCK_READY); S.inta = 0; S.fh_int = 0; S.rx_enabled = 0; S.chick = 0;
}

/* ---- commands --------------------------------------------------------------------------------- */
static int gather(const tfh_tfd *t, u8 *out, int max)
{
    int n = 0;
    if (t->num_tbs < 1 || t->num_tbs > TFH_TBS) { sim_err("TFD with %d buffers", t->num_tbs); return -1; }
    if (t->tb[0].len > FIRST_TB) sim_err("TFD: first buffer %d bytes (max %d)", t->tb[0].len, FIRST_TB);
    for (int i = 0; i < t->num_tbs; i++) {
        if (n + t->tb[i].len > max || !t->tb[i].addr) { sim_err("TFD: bad buffer %d", i); return -1; }
        memcpy(out + n, (void *)(uintptr_t)t->tb[i].addr, t->tb[i].len);
        n += t->tb[i].len;
    }
    return n;
}

static void scan_probe_out(const scan_req_umac *c)
{
    wifi_scan_req req;
    u8 probe[600];
    int n = 0, passive = (c->general.flags & SCAN_GEN_FORCE_PASSIVE) != 0, any = 0;
    memset(&req, 0, sizeof req);
    for (int i = 0; i < c->channels.count; i++) if (c->channels.ch[i].flags & 0xFFFFF) any = 1;
    req.passive = passive || !any;
    if (!req.passive) {
        const scan_probe_req *pr = &c->probe.preq;
        const scan_ssid *s = &c->probe.direct_scan[0];
        if (pr->mac_header.len != 26 || pr->buf[24] != 0 || pr->buf[25] != 0) sim_err("scan: probe template header");
        memcpy(probe, pr->buf, 24); n = 24;
        probe[n++] = 0; probe[n++] = s->len; memcpy(probe + n, s->ssid, s->len); n += s->len;
        memcpy(probe + n, pr->buf + pr->band_data[0].offset, pr->band_data[0].len); n += pr->band_data[0].len;
        if (memcmp(probe + 10, S.mac, 6)) sim_err("scan: probe request from the wrong address");
        if (!pr->band_data[0].len || !pr->band_data[1].len) sim_err("scan: probe template without band elements");
    }
    S.scanning = 1;
    air_scan(&req, probe, n);
}

static void command(const u8 *b, int len, u32 idx)
{
    const profile *p = S.p;
    int wide = b[1] != 0, hl = wide ? 8 : 4;
    u32 id = wide ? WIDE(b[1], b[0]) : b[0];
    const u8 *d = b + hl;
    int n = len - hl;
    u8 resp[600];
    int rl = 4;
    memset(resp, 0, sizeof resp);
    if (b[2] != (u8)idx || b[3] != 0) { proto_err(id, idx, "command header: wrong index or queue"); return; }
    if (wide && le16(b + 4) != n) { proto_err(id, (u32)n, "wide command header: length field wrong"); return; }
    if (S.crash_next_cmd) { S.crash_next_cmd = 0; fw_assert(0x1234, id, 0, "injected by the test"); return; }
#define NEED(l) if (n != (int)(l)) { proto_err(id, (u32)n, "command length does not match the firmware's version of it"); return; }
#define REQUIRE(c, why) if (!(c)) { proto_err(id, 0, why); return; }
    if (id != CMD_INIT_EXTENDED_CFG && id != CMD_NVM_ACCESS_COMPLETE && id != CMD_NVM_GET_INFO) REQUIRE(S.init_done, "command before INIT_COMPLETE")
    switch (id) {
    case CMD_INIT_EXTENDED_CFG: NEED(4) REQUIRE(le32(d) == 2, "init flags") S.init1 = 1; break;
    case CMD_NVM_ACCESS_COMPLETE: NEED(4) REQUIRE(S.init1, "NVM_ACCESS_COMPLETE before INIT_EXTENDED_CFG") S.init_done = 1; notify(CMD_INIT_COMPLETE, resp, 4); break;
    case CMD_NVM_GET_INFO: {
        NEED(4)
        nvm_get_info_rsp *r = (nvm_get_info_rsp *)resp;
        r->general.n_hw_addrs = 1;
        r->mac_sku_flags = NVM_SKU_BAND_24 | NVM_SKU_BAND_52 | NVM_SKU_11N | NVM_SKU_11AC | NVM_SKU_11AX;
        r->phy.tx_chains = 3; r->phy.rx_chains = 3;
        r->regulatory.lar_enabled = 1; r->regulatory.n_channels = 51;
        for (int i = 0; i < 51; i++) {
            static const u8 ch[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 36, 40, 44, 48, 52, 56, 60, 64 };
            int c = i < 22 ? ch[i] : i < 42 ? 68 + 4 * (i - 22) : 149 + 4 * (i - 42);
            u32 f = NVM_CHAN_VALID | NVM_CHAN_ACTIVE;
            if (c >= 12 && c <= 14) f = 0;
            if (c >= 52 && c <= 144) f = NVM_CHAN_VALID | NVM_CHAN_RADAR;
            if (c > 165) f = 0;
            r->regulatory.channel_profile[i] = f;
        }
        rl = sizeof *r;
        break;
    }
    case CMD_TX_ANT_CONFIGURATION: NEED(4) REQUIRE(le32(d) == 3, "TX antennas") break;
    case CMD_BT_CONFIG: NEED(8) break;
    case CMD_SOC_CONFIGURATION: NEED(8) REQUIRE((le32(d) & 1) == (p->device == 0xA0F0 ? 0u : 1u), "SoC configuration: discrete flag") break;
    case CMD_DQA_ENABLE: NEED(4) REQUIRE(le32(d) == 0, "DQA: command queue") break;
    case CMD_POWER_TABLE: NEED(4) break;
    case CMD_MCC_UPDATE: NEED(28) REQUIRE(le16(d) == ('Z' << 8 | 'Z') && d[2] == 0x10, "MCC") rl = 16; break;
    case WIDE(GRP_LONG, CMD_SCAN_CFG): NEED(12) REQUIRE(d[2] == 0xFF && le32(d + 4) == 3 && le32(d + 8) == 3, "scan configuration") break;
    case CMD_BEACON_FILTERING: NEED(60) break;
    case WIDE(GRP_LONG, CMD_SCAN_REQ_UMAC): {
        NEED(sizeof(scan_req_umac))
        const scan_req_umac *c = (const scan_req_umac *)d;
        REQUIRE(!S.scanning, "scan while a scan runs")
        REQUIRE(c->channels.count > 0 && c->channels.count <= 51, "scan: channel count")
        REQUIRE(c->periodic.schedule[0].iter_count == 1 && c->general.active_dwell[0] && c->general.passive_dwell[0], "scan: dwell / schedule")
        for (int i = 0; i < c->channels.count; i++) {
            const scan_chan_cfg *ch = &c->channels.ch[i];
            int band = p->scan_ver >= 17 ? (int)(ch->flags >> 30) : ch->band;
            REQUIRE(ch->channel_num && band == (ch->channel_num > 14 ? PHY_BAND_5 : PHY_BAND_24) && ch->iter_count == 1, "scan: channel entry")
            if (ch->channel_num >= 52 && ch->channel_num <= 144) REQUIRE(!(ch->flags & 0xFFFFF), "scan: probing on a radar channel")
        }
        scan_probe_out(c);
        break;
    }
    case CMD_PHY_CONTEXT: {
        NEED(p->uhb ? sizeof(phy_ctx_cmd_uhb) : sizeof(phy_ctx_cmd))
        u32 action = le32(d + 4);
        int chan = p->uhb ? (int)le32(d + 8) : d[9], band = p->uhb ? d[12] : d[8];
        REQUIRE(le32(d) == 0, "PHY context id")
        if (action == CTXT_ADD) { REQUIRE(!S.phy, "PHY context added twice") S.phy = 1; }
        else if (action == CTXT_MODIFY) { REQUIRE(S.phy, "PHY context modified before add") }
        else if (action == CTXT_REMOVE) { REQUIRE(S.phy && !S.bind, "PHY context removed while bound / not there") S.phy = 0; break; }
        else { REQUIRE(0, "PHY context action") }
        REQUIRE(chan >= 1 && band == (chan > 14 ? PHY_BAND_5 : PHY_BAND_24), "PHY context: channel / band")
        if (p->phy_ver == 3) REQUIRE(le32(d + (p->uhb ? 20 : 16)) != 0, "PHY context v3: RX chains")
        S.chan = chan; S.band = chan > 14;
        break;
    }
    case CMD_RLC_CONFIG: REQUIRE(p->rlc, "RLC command on a firmware without it") NEED(sizeof(rlc_config_cmd)) REQUIRE(S.phy, "RLC without a PHY context") break;
    case CMD_MAC_CONTEXT: {
        NEED(sizeof(mac_ctx_cmd))
        const mac_ctx_cmd *c = (const mac_ctx_cmd *)d;
        if (c->action == CTXT_REMOVE) { REQUIRE(S.mac_ctx && !S.bind, "MAC context removed while bound / not there") S.mac_ctx = 0; S.assoc = 0; break; }
        if (c->action == CTXT_ADD) { REQUIRE(!S.mac_ctx, "MAC context added twice") S.mac_ctx = 1; }
        else REQUIRE(c->action == CTXT_MODIFY && S.mac_ctx, "MAC context modify")
        REQUIRE(c->mac_type == MAC_TYPE_BSS_STA && !memcmp(c->node_addr, S.mac, 6), "MAC context: type / address")
        REQUIRE(c->ofdm_rates && (c->filter_flags & MAC_FILTER_ACCEPT_GRP), "MAC context: rates / filter")
        if (c->sta.is_assoc) REQUIRE(S.sta && c->sta.bi && c->sta.dtim_interval && c->sta.assoc_id, "MAC context: association data")
        memcpy(S.bssid, c->bssid_addr, 6);
        S.assoc = (int)c->sta.is_assoc;
        break;
    }
    case CMD_BINDING: {
        NEED(sizeof(binding_cmd))
        const binding_cmd *c = (const binding_cmd *)d;
        if (c->action == CTXT_REMOVE) { REQUIRE(S.bind && !S.sta, "binding removed with a station on it / not there") S.bind = 0; break; }
        REQUIRE(c->action == CTXT_ADD && !S.bind && S.phy && S.mac_ctx, "binding needs a PHY and a MAC context")
        REQUIRE(c->macs[0] == 0 && c->macs[1] == 0xFFFFFFFF && c->macs[2] == 0xFFFFFFFF && c->phy == 0, "binding contents")
        S.bind = 1;
        break;
    }
    case CMD_ADD_STA: {
        NEED(sizeof(add_sta_cmd))
        const add_sta_cmd *c = (const add_sta_cmd *)d;
        REQUIRE(S.bind && c->sta_id == 0 && !memcmp(c->addr, S.bssid, 6), "ADD_STA: needs the binding; address = BSSID")
        if (c->add_modify) { REQUIRE(S.sta, "ADD_STA modify before add") } else { REQUIRE(!S.sta, "station added twice") S.sta = 1; }
        resp[0] = 1;
        break;
    }
    case CMD_REMOVE_STA: NEED(4) REQUIRE(S.sta, "REMOVE_STA without a station") S.sta = 0; S.txq_on = 0; S.assoc = 0; break;
    case CMD_SCD_QUEUE_CFG: case CMD_SCD_QUEUE_CONFIG: {
        u64 tfd, bc; int tid, sta;
        if (id == CMD_SCD_QUEUE_CFG) {
            REQUIRE(p->queue_ver == 0, "old queue command on a firmware that wants the new one") NEED(sizeof(tx_queue_cfg_cmd))
            const tx_queue_cfg_cmd *c = (const tx_queue_cfg_cmd *)d;
            REQUIRE(c->flags == 1 && c->cb_size == 5, "queue configuration")
            tfd = c->tfdq_addr; bc = c->byte_cnt_addr; tid = c->tid; sta = c->sta_id;
        } else {
            REQUIRE(p->queue_ver == 3, "new queue command on a firmware that wants the old one") NEED(sizeof(scd_queue_cfg_cmd))
            const scd_queue_cfg_cmd *c = (const scd_queue_cfg_cmd *)d;
            REQUIRE(c->operation == 0 && c->cb_size == 5 && c->sta_mask == 1, "queue configuration")
            tfd = c->tfdq_dram_addr; bc = c->bc_dram_addr; tid = c->tid; sta = 0;
        }
        REQUIRE(S.sta && sta == 0 && tid == 15 && tfd && bc, "queue: station 0, TID 15, ring addresses")
        S.txq = (tfh_tfd *)(uintptr_t)tfd; S.txq_bc = (u16 *)(uintptr_t)bc; S.tx_rd = 0; S.txq_on = 1;
        tx_queue_cfg_rsp *r = (tx_queue_cfg_rsp *)resp;
        r->queue_number = 1;
        rl = sizeof *r;
        break;
    }
    case CMD_SESSION_PROTECTION: NEED(sizeof(session_prot_cmd)) REQUIRE(S.sta && le32(d + 12) > 0, "session protection") S.session_at = host_now + 3; break;
    case CMD_MCAST_FILTER: NEED(12) REQUIRE(S.assoc && !memcmp(d + 4, S.bssid, 6), "multicast filter") break;
    case CMD_TIME_QUOTA: NEED(48) REQUIRE(!p->dynamic_quota, "quota command on a firmware with dynamic quota") REQUIRE(le32(d + 4) == 128, "quota") break;
    case CMD_MAC_PM_POWER_TABLE: NEED(40) REQUIRE(S.mac_ctx, "MAC power without a MAC context") S.ps = le16(d + 4) & 1; break;
    case CMD_TLC_MNG_CONFIG: NEED(28) REQUIRE(S.sta && S.assoc && d[6] == 3 && le16(d + 10), "TLC: station, chains, rates") break;
    default: proto_err(id, (u32)n, "unknown command"); return;
    }
    queue_packet(b[0], b[1], (u8)idx, 0, resp, rl);
}

static void tx_one(u32 idx)
{
    static u8 b[8192], f[4200];
    const profile *p = S.p;
    const tfh_tfd *t = &S.txq[idx];
    int n = gather(t, b, sizeof b);
    if (n < 0) return;
    if (t->num_tbs < 2 || t->tb[0].len != FIRST_TB) { proto_err(0x1C, idx, "TX TFD: first buffer must be 20 bytes"); return; }
    if (b[0] != CMD_TX || b[2] != (u8)idx || b[3] != 1) { proto_err(0x1C, idx, "TX command header"); return; }
    u32 len, offload, flags, rate; int cs;
    if (p->gen3) { const tx_cmd_gen3 *c = (const tx_cmd_gen3 *)(b + 4); len = c->len; offload = c->offload_assist; flags = c->flags; rate = c->rate_n_flags; cs = sizeof *c; }
    else { const tx_cmd_gen2 *c = (const tx_cmd_gen2 *)(b + 4); len = c->len; offload = c->offload_assist; flags = c->flags; rate = c->rate_n_flags; cs = sizeof *c; }
    int hl = (int)((offload >> 8) & 0x1F) * 2, pad = (offload & TX_OFFLD_PAD) ? (4 - (hl & 3)) & 3 : 0;
    if (hl < 24 || 4 + cs + hl + pad + ((int)len - hl) != n) { proto_err(0x1C, (u32)n, "TX: lengths do not add up (header size, padding, frame length)"); return; }
    if ((hl & 3) && !pad) { proto_err(0x1C, 0, "TX: header not padded to 4 bytes"); return; }
    if (!(flags & TX_FLAGS_ENCRYPT_DIS)) sim_err("TX: the driver asked the firmware to encrypt (no key was installed)");
    memcpy(f, b + 4 + cs, (size_t)hl);
    memcpy(f + hl, b + 4 + cs + hl + pad, len - (u32)hl);
    int mgmt = (f[0] & 0x0C) == 0;
    if (mgmt && !(flags & TX_FLAGS_CMD_RATE)) sim_err("TX: management frame without a fixed rate");
    if ((flags & TX_FLAGS_CMD_RATE)) {
        u32 want = p->tx_notif_ver > 6 ? ((S.band ? 1u << 8 : 0) | 1u << 14) : ((S.band ? 13 : (10 | 1u << 9)) | 1u << 14);
        if (rate != want) sim_err("TX: rate_n_flags %08x, expected %08x for this firmware's rate format", rate, want);
    }
    int chunks = (2 + t->num_tbs * 10 + 63) / 64 - 1;
    u16 bc = p->gen3 ? (u16)(len | (u32)chunks << 14) : (u16)((len + 3) / 4 | (u32)chunks << 12);
    if (S.txq_bc[idx] != bc) sim_err("TX: byte-count table entry %04x, expected %04x", S.txq_bc[idx], bc);
    if (memcmp(f + 10, S.mac, 6)) sim_err("TX: frame from a foreign address");
    air_tx(f, (int)len);
    u8 r[48];
    memset(r, 0, sizeof r);
    r[0] = 1; wle16(r + 40, TX_STATUS_SUCCESS); wle32(r + 44, (idx + 1) & 0xFFF);
    queue_packet(CMD_TX, 0, (u8)idx, 1, r, 48);
}

/* ---- the radio ---------------------------------------------------------------------------------- */
static void rx_from_air(const u8 *f, int len, int chan, int rssi)
{
    u8 b[4200];
    if (!S.booted || !S.init_done || len < 24 || len > 4000) return;
    int beacon = (f[0] & 0xFC) == 0x80 || (f[0] & 0xFC) == 0x50;
    if (S.scanning) { if (!beacon) return; }
    else {
        if (!S.mac_ctx || chan != S.chan) return;
        if (memcmp(f + 4, S.mac, 6) && !(f[4] & 1)) return;
        if (memcmp(f + 10, S.bssid, 6)) return;
    }
    int hl = wifi_hdrlen(f, len), pad = hl > 0 && (hl & 3) ? 2 : 0, dsz = S.p->gen3 ? RX_DESC_SIZE_V3 : RX_DESC_SIZE_V1;
    rx_mpdu_desc *d = (rx_mpdu_desc *)b;
    memset(b, 0, sizeof(rx_mpdu_desc));
    d->mpdu_len = (u16)(len + pad);
    d->mac_flags2 = pad ? RX_MPDU_MFLG2_PAD : 0;
    d->status = RX_MPDU_STATUS_CRC_OK | RX_MPDU_STATUS_OVERRUN_OK;
    if (S.p->gen3) { d->v3.energy_a = (u8)-rssi; d->v3.energy_b = (u8)(-rssi + 6); d->v3.channel = (u8)chan; d->v3.gp2_on_air_rise = (u32)host_now * 1000; }
    else { d->v1.energy_a = (u8)-rssi; d->v1.energy_b = (u8)(-rssi + 6); d->v1.channel = (u8)chan; d->v1.gp2_on_air_rise = (u32)host_now * 1000; }
    if (pad) { memcpy(b + dsz, f, (size_t)hl); b[dsz + hl] = b[dsz + hl + 1] = 0; memcpy(b + dsz + hl + 2, f + hl, (size_t)(len - hl)); }
    else memcpy(b + dsz, f, (size_t)len);
    notify(CMD_RX_MPDU, b, dsz + len + pad);
}
static void scan_done(void)
{
    scan_complete c;
    if (!S.scanning) return;
    memset(&c, 0, sizeof c);
    c.status = 1;
    S.scanning = 0;
    notify(CMD_SCAN_COMPLETE_UMAC, &c, sizeof c);
}

void iwlsim_step(void)
{
    if (!S.p) return;
    if (S.booted && !S.alive_sent && (int)host_now >= S.alive_at) {
        S.inta |= INT_ALIVE;
        if (S.rx_enabled) {
            alive_resp a;
            memset(&a, 0, sizeof a);
            a.status = ALIVE_STATUS_OK;
            a.lmac[0].ucode_major = 72; a.lmac[0].dbg.error_event_table_ptr = 0x00800000;
            a.umac.umac_major = 72; a.umac.dbg.error_info_addr = 0x00C00000;
            a.sku_id[0] = 0x11; a.sku_id[1] = 0x22; a.sku_id[2] = 0x33;
            u8 buf[144];
            memset(buf, 0, sizeof buf);
            memcpy(buf, &a, sizeof a);
            notify(CMD_ALIVE, buf, S.p->alive_len);
            S.alive_sent = 1;
        }
    }
    if (S.session_at && host_now >= S.session_at) { u32 n[4] = { 0, 1, 1, 0 }; S.session_at = 0; notify(CMD_SESSION_PROTECTION_NOTIF, n, 16); }
    if (S.pnvm_at && host_now >= S.pnvm_at) { u32 st = 0; S.pnvm_at = 0; notify(CMD_PNVM_INIT_COMPLETE, &st, 4); }
    flush_rx();
}

/* ---- the register file ------------------------------------------------------------------------- */
static void need_lock(const char *what) { if (!(S.gp & GP_MAC_ACCESS_REQ)) { S.nic_lock_violations++; sim_err("%s without holding MAC access", what); } }

u32 iwl_os_read32(iwl_softc *sc, u32 reg)
{
    (void)sc;
    u32 macbase = S.p->gen3 ? 0x30 : 0x380;
    switch (reg) {
    case CSR_HW_IF_CONFIG: return S.hw_if;
    case CSR_INT: return S.inta;
    case CSR_INT_MASK: return S.int_mask;
    case CSR_FH_INT_STATUS: return S.fh_int;
    case CSR_RESET: return S.reset;
    case CSR_GP_CNTRL: return S.gp | GP_HW_RF_KILL_SW;
    case CSR_HW_REV: return S.p->hw_rev;
    case CSR_HW_RF_ID: return 0x0010A100;
    case HBUS_TARG_PRPH_RDAT: {
        need_lock("periphery read");
        u32 a = S.prph_raddr & (S.p->gen3 ? 0x00FFFFFF : 0x000FFFFF), off = S.p->gen3 ? UMAC_PRPH_OFFSET_AX210 : 0;
        if (a == ((UREG_DOORBELL_TO_ISR6 + off) & (S.p->gen3 ? 0x00FFFFFF : 0x000FFFFF))) return S.doorbell;
        return 0;
    }
    case HBUS_TARG_MEM_RDAT: {
        need_lock("memory read");
        u32 a = S.mem_raddr, v = 0;
        if (a >= 0x00800000 && a < 0x00800000 + 96) v = S.errtbl[0][(a - 0x00800000) / 4];
        if (a >= 0x00C00000 && a < 0x00C00000 + 96) v = S.errtbl[1][(a - 0x00C00000) / 4];
        S.mem_raddr += 4;
        return v;
    }
    default:
        if (reg == macbase + 8) return (u32)S.mac[0] << 24 | (u32)S.mac[1] << 16 | (u32)S.mac[2] << 8 | S.mac[3];
        if (reg == macbase + 12) return (u32)S.mac[4] << 8 | S.mac[5];
        return 0;
    }
}

void iwl_os_write32(iwl_softc *sc, u32 reg, u32 v)
{
    (void)sc;
    switch (reg) {
    case CSR_HW_IF_CONFIG: S.hw_if = v; break;                                     /* NIC_READY reads back as written */
    case CSR_INT: S.inta &= ~v; break;
    case CSR_INT_MASK: S.int_mask = v; break;
    case CSR_FH_INT_STATUS: S.fh_int &= ~v; break;
    case CSR_RESET:
        if (v & RESET_SW_RESET) { reset_device(); S.reset = 0; }
        if (v & RESET_STOP_MASTER) S.reset |= RESET_MASTER_DISABLED | RESET_STOP_MASTER;
        break;
    case CSR_GP_CNTRL:
        S.gp = v & ~GP_MAC_CLOCK_READY;
        if (v & GP_INIT_DONE) S.gp |= GP_MAC_CLOCK_READY;
        break;
    case CSR_CTXT_INFO_BA: S.ctxt_ba = (S.ctxt_ba & ~0xFFFFFFFFull) | v; break;
    case CSR_CTXT_INFO_BA + 4: S.ctxt_ba = (S.ctxt_ba & 0xFFFFFFFF) | (u64)v << 32; break;
    case CSR_CTXT_INFO_ADDR: S.ctxt3_addr = (S.ctxt3_addr & ~0xFFFFFFFFull) | v; break;
    case CSR_CTXT_INFO_ADDR + 4: S.ctxt3_addr = (S.ctxt3_addr & 0xFFFFFFFF) | (u64)v << 32; break;
    case CSR_IML_DATA_ADDR: S.iml_addr = (S.iml_addr & ~0xFFFFFFFFull) | v; break;
    case CSR_IML_DATA_ADDR + 4: S.iml_addr = (S.iml_addr & 0xFFFFFFFF) | (u64)v << 32; break;
    case CSR_IML_SIZE_ADDR: S.iml_size = v; break;
    case HBUS_TARG_PRPH_WADDR: S.prph_waddr = v; break;
    case HBUS_TARG_PRPH_RADDR: S.prph_raddr = v; break;
    case HBUS_TARG_MEM_RADDR: S.mem_raddr = v; break;
    case HBUS_TARG_PRPH_WDAT: {
        need_lock("periphery write");
        u32 mask = S.p->gen3 ? 0x00FFFFFF : 0x000FFFFF, off = S.p->gen3 ? UMAC_PRPH_OFFSET_AX210 : 0, a = S.prph_waddr & mask;
        if ((S.prph_waddr >> 24) != 3) sim_err("periphery address without the access bits");
        if (a == ((UREG_CHICK + off) & mask)) S.chick = v;
        else if (a == ((UREG_CPU_INIT_RUN + off) & mask)) { if (v == 1) boot(); }
        else if (a == ((UREG_DOORBELL_TO_ISR6 + off) & mask)) {
            S.doorbell = v;
            if (v & UREG_DOORBELL_PNVM) {
                if (!S.alive_sent) sim_err("PNVM doorbell before alive");
                if (S.scratch->ctrl.pnvm_cfg.pnvm_size != S.pnvm_want_len ||
                    memcmp((void *)(uintptr_t)S.scratch->ctrl.pnvm_cfg.pnvm_base_addr, S.pnvm_want, S.pnvm_want_len)) sim_err("PNVM data wrong (size %u, expected %u)", S.scratch->ctrl.pnvm_cfg.pnvm_size, S.pnvm_want_len);
                S.pnvm_at = host_now + 5;
            }
        } else sim_err("write to unknown periphery register %08x", S.prph_waddr);
        break;
    }
    case RFH_Q0_FRBDCB_WIDX_TRG:
        if (v & 7) sim_err("RX write index %u is not a multiple of 8", v);
        S.rx_widx = v % RX_RING; S.rx_enabled = S.booted;
        break;
    case HBUS_TARG_WRPTR: {
        static u8 b[8192];
        u32 q = v >> 16, idx = v & 0xFFFF;
        if (!S.booted || S.asserted) break;
        if (q == 0) {
            while (S.cmd_rd != idx % TX_RING && !S.asserted) {
                int n = gather(&S.cmdq[S.cmd_rd], b, sizeof b);
                u32 i = S.cmd_rd;
                S.cmd_rd = (S.cmd_rd + 1) % TX_RING;
                if (n >= 4) command(b, n, i);
            }
        } else if (q == 1 && S.txq_on) {
            while (S.tx_rd != idx % TX_RING && !S.asserted) { u32 i = S.tx_rd; S.tx_rd = (S.tx_rd + 1) % TX_RING; tx_one(i); }
        } else sim_err("write pointer for queue %u, which is not enabled", q);
        break;
    }
    default: break;
    }
}

void *iwl_os_dma_alloc(iwl_softc *sc, size_t bytes, u64 *phys)
{
    (void)sc;
    void *p = aligned_alloc(4096, (bytes + 4095) & ~(size_t)4095);
    if (p) memset(p, 0, (bytes + 4095) & ~(size_t)4095);
    *phys = (u64)(uintptr_t)p;
    return p;
}
void iwl_os_sleep_ms(iwl_softc *sc, int ms) { (void)sc; while (ms-- > 0) { if (host_pump) host_pump(); else { host_now++; iwlsim_step(); } } }
void iwl_os_udelay(iwl_softc *sc, int us) { (void)sc; (void)us; }
int iwl_os_read_file(iwl_softc *sc, const char *name, u8 **data, u32 *len)
{
    (void)sc;
    const u8 *src = NULL; u32 n = 0;
    if (!strcmp(name, S.p->fwname)) { src = S.fw; n = S.fw_len; }
    else if (S.p->pnvmname && !strcmp(name, S.p->pnvmname)) { src = S.pnvm; n = S.pnvm_len; }
    if (!src) return -1;
    *data = malloc(n); memcpy(*data, src, n); *len = n;
    return 0;
}
void iwl_os_free_file(iwl_softc *sc, u8 *data) { (void)sc; free(data); }

void iwlsim_command(const char *c)
{
    if (!strcmp(c, "crash")) S.crash_next_cmd = 1;
    else if (!strcmp(c, "assert")) fw_assert(0x5678, 1, 2, "injected by the test (spontaneous)");
}

wifi_dev *iwlsim_create(const char *name)
{
    static const u8 mac[6] = { 0x00, 0x21, 0x6A, 0x50, 0x4F, 0x52 };
    for (unsigned i = 0; i < sizeof profiles / sizeof profiles[0]; i++) if (!strcmp(profiles[i].name, name)) S.p = &profiles[i];
    if (!S.p) return NULL;
    memcpy(S.mac, mac, 6);
    S.pend = calloc(PEND, sizeof *S.pend);
    make_files();
    S.sc.cfg = iwl_find_cfg(S.p->device);
    S.sc.irq_mode = 1;
    air_rx = rx_from_air;
    air_scan_done = scan_done;
    if (!S.sc.cfg || iwl_attach(&S.sc) < 0) return NULL;
    return &S.sc.wd;
}
