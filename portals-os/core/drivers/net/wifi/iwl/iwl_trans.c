/*
 * iwl_trans.c - the PCIe transport of the AX200/AX210-class cards: register
 * access, power-up (APM), handing the firmware image and the rings to the
 * device in a "context info" block, the RX ring, the command queue and the
 * frame queue (256-byte TFDs with 64-bit buffer pointers).
 *
 * Bring-up in short:
 *   1. NIC_READY handshake, software reset, APM init (wait for the clock)
 *   2. rings and the context info in DMA memory; every firmware section in
 *      a DMA buffer of its own, listed in the context info (LMAC, UMAC and
 *      paging sections apart)
 *   3. context info address -> CSR, "CPU init run": the device's ROM pulls
 *      the image in by itself and starts it
 *   4. the ALIVE interrupt, then the alive notification on the RX ring
 * Interrupts: MSI (or INTx), only used to wake the wifi thread; the thread
 * reads and acknowledges the causes and also polls every 10 ms, so a lost or
 * unroutable interrupt slows things down but does not stop them.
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

_Static_assert(sizeof(tfh_tfd) == 256, "TFD");
_Static_assert(sizeof(ctxt_info) == 1792, "context info");
_Static_assert(sizeof(ctxt_info_gen3) == 0x68, "context info gen3");
_Static_assert(sizeof(rx_completion_desc) == 32 && sizeof(rx_transfer_desc) == 16, "RX descriptors");

u32  iwl_rd(iwl_softc *sc, u32 reg) { return iwl_os_read32(sc, reg); }
void iwl_wr(iwl_softc *sc, u32 reg, u32 v) { iwl_os_write32(sc, reg, v); }
static void setbits(iwl_softc *sc, u32 reg, u32 b) { iwl_wr(sc, reg, iwl_rd(sc, reg) | b); }
static void clrbits(iwl_softc *sc, u32 reg, u32 b) { iwl_wr(sc, reg, iwl_rd(sc, reg) & ~b); }

static int poll_bits(iwl_softc *sc, u32 reg, u32 mask, u32 want, int timeout_us)
{
    for (int t = 0; t <= timeout_us; t += 10) {
        if ((iwl_rd(sc, reg) & mask) == want) return 0;
        iwl_os_udelay(sc, 10);
    }
    return -1;
}

/* ---- "NIC access": the MAC must be awake for periphery registers ---------------- */
int iwl_nic_lock(iwl_softc *sc)
{
    setbits(sc, CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
    if (poll_bits(sc, CSR_GP_CNTRL, GP_MAC_CLOCK_READY | GP_GOING_TO_SLEEP, GP_MAC_CLOCK_READY, 150000) == 0) return 1;
    ILOG("the MAC does not wake up (GP_CNTRL %08x)\n", iwl_rd(sc, CSR_GP_CNTRL));
    return 0;
}
void iwl_nic_unlock(iwl_softc *sc) { clrbits(sc, CSR_GP_CNTRL, GP_MAC_ACCESS_REQ); }

u32 iwl_read_prph(iwl_softc *sc, u32 addr)
{
    iwl_wr(sc, HBUS_TARG_PRPH_RADDR, (addr & sc->prph_mask) | (3u << 24));
    return iwl_rd(sc, HBUS_TARG_PRPH_RDAT);
}
void iwl_write_prph(iwl_softc *sc, u32 addr, u32 v)
{
    iwl_wr(sc, HBUS_TARG_PRPH_WADDR, (addr & sc->prph_mask) | (3u << 24));
    iwl_wr(sc, HBUS_TARG_PRPH_WDAT, v);
}

int iwl_read_mem(iwl_softc *sc, u32 addr, u32 *out, int words)
{
    if (!iwl_nic_lock(sc)) return -1;
    iwl_wr(sc, HBUS_TARG_MEM_RADDR, addr);
    for (int i = 0; i < words; i++) out[i] = iwl_rd(sc, HBUS_TARG_MEM_RDAT);
    iwl_nic_unlock(sc);
    return 0;
}

/* ---- power-up ----------------------------------------------------------------------- */
static int prepare_hw(iwl_softc *sc)
{
    setbits(sc, CSR_HW_IF_CONFIG, HW_IF_NIC_READY);
    if (poll_bits(sc, CSR_HW_IF_CONFIG, HW_IF_NIC_READY, HW_IF_NIC_READY, 5000) == 0) return 0;
    setbits(sc, CSR_HW_IF_CONFIG, HW_IF_PREPARE);          /* ask the management engine to let go */
    for (int t = 0; t < 150; t += 25) {
        setbits(sc, CSR_HW_IF_CONFIG, HW_IF_NIC_READY);
        if (poll_bits(sc, CSR_HW_IF_CONFIG, HW_IF_NIC_READY, HW_IF_NIC_READY, 5000) == 0) return 0;
        iwl_os_sleep_ms(sc, 25);
    }
    ILOG("the card does not become ready (HW_IF_CONFIG %08x)\n", iwl_rd(sc, CSR_HW_IF_CONFIG));
    return -1;
}

static int apm_init(iwl_softc *sc)
{
    setbits(sc, CSR_GIO_CHICKEN_BITS, GIO_DIS_L0S_EXIT_TIMER);
    setbits(sc, CSR_GIO_CHICKEN_BITS, GIO_L1A_NO_L0S_RX);
    setbits(sc, CSR_DBG_HPET_MEM, 0xFFFF0000);
    setbits(sc, CSR_HW_IF_CONFIG, HW_IF_HAP_WAKE_L1A);
    setbits(sc, CSR_GP_CNTRL, GP_INIT_DONE);
    if (poll_bits(sc, CSR_GP_CNTRL, GP_MAC_CLOCK_READY, GP_MAC_CLOCK_READY, 25000) < 0) {
        ILOG("the MAC clock does not start (GP_CNTRL %08x)\n", iwl_rd(sc, CSR_GP_CNTRL));
        return -1;
    }
    return 0;
}

static void disable_interrupts(iwl_softc *sc)
{
    iwl_wr(sc, CSR_INT_MASK, 0);
    iwl_wr(sc, CSR_INT, 0xFFFFFFFF);
    iwl_wr(sc, CSR_FH_INT_STATUS, 0xFFFFFFFF);
}

void iwl_trans_stop(iwl_softc *sc)
{
    disable_interrupts(sc);
    sc->started = sc->alive = 0;
    setbits(sc, CSR_RESET, RESET_STOP_MASTER);
    poll_bits(sc, CSR_RESET, RESET_MASTER_DISABLED, RESET_MASTER_DISABLED, 100000);
    clrbits(sc, CSR_GP_CNTRL, GP_INIT_DONE);
    setbits(sc, CSR_RESET, RESET_SW_RESET);
    iwl_os_sleep_ms(sc, 5);
}

static void nic_config(iwl_softc *sc)
{
    /* MAC step/dash from the revision register, radio type/step/dash from the firmware's PHY configuration */
    u32 v = iwl_rd(sc, CSR_HW_IF_CONFIG) & ~(0x3u | 0xCu | 0xC00u | 0x3000u | 0xC000u | 0x100u | 0x200u);
    v |= (sc->hw_rev & 3) | (sc->hw_rev & 0xC);
    v |= (sc->fw.phy_config & 3) << 10 | ((sc->fw.phy_config >> 2) & 3) << 14 | ((sc->fw.phy_config >> 4) & 3) << 12;
    iwl_wr(sc, CSR_HW_IF_CONFIG, v);
}

/* ---- memory ----------------------------------------------------------------------- */
static int alloc_txq(iwl_softc *sc, iwl_txq *q, int qid)
{
    q->qid = qid;
    q->tfd = iwl_os_dma_alloc(sc, sizeof(tfh_tfd) * TX_RING, &q->tfd_phys);
    q->bc = iwl_os_dma_alloc(sc, 2 * BC_TBL_GEN3, &q->bc_phys);
    q->buf = iwl_os_dma_alloc(sc, (size_t)TXQ_SLOT * TX_RING, &q->buf_phys);
    return q->tfd && q->bc && q->buf ? 0 : -1;
}

static int alloc_rings(iwl_softc *sc)
{
    if (sc->rx_buf) return 0;
    sc->rx_free = iwl_os_dma_alloc(sc, (sc->cfg->gen3 ? sizeof(rx_transfer_desc) : 8) * RX_RING, &sc->rx_free_phys);
    sc->rx_used = iwl_os_dma_alloc(sc, (sc->cfg->gen3 ? sizeof(rx_completion_desc) : 4) * RX_RING, &sc->rx_used_phys);
    sc->rx_stat = iwl_os_dma_alloc(sc, 4096, &sc->rx_stat_phys);
    sc->rx_buf = iwl_os_dma_alloc(sc, (size_t)RX_BUF * RX_RING, &sc->rx_buf_phys);
    sc->ctxt = iwl_os_dma_alloc(sc, 4096, &sc->ctxt_phys);
    sc->ctxt3 = (ctxt_info_gen3 *)sc->ctxt;
    if (!sc->rx_free || !sc->rx_used || !sc->rx_stat || !sc->rx_buf || !sc->ctxt) return -1;
    if (sc->cfg->gen3) {
        sc->scratch = iwl_os_dma_alloc(sc, 4096, &sc->scratch_phys);
        sc->prph_info = iwl_os_dma_alloc(sc, 4096, &sc->prph_info_phys);
        if (!sc->scratch || !sc->prph_info) return -1;
    }
    if (alloc_txq(sc, &sc->txq[0], 0) < 0 || alloc_txq(sc, &sc->txq[1], 1) < 0) return -1;
    return 0;
}

static void post_rx_buffers(iwl_softc *sc)
{
    for (int i = 0; i < RX_RING; i++) {
        u64 a = sc->rx_buf_phys + (u64)i * RX_BUF;
        if (sc->cfg->gen3) { rx_transfer_desc *d = sc->rx_free; d[i].rbid = (u16)i; d[i].addr = a; }
        else ((u64 *)sc->rx_free)[i] = a;
    }
}

static void reset_rings(iwl_softc *sc)
{
    memset(sc->rx_stat, 0, 4096);
    memset(sc->rx_used, 0, (sc->cfg->gen3 ? sizeof(rx_completion_desc) : 4) * RX_RING);
    post_rx_buffers(sc);
    sc->rx_cur = 0;
    for (int i = 0; i < 2; i++) {
        iwl_txq *q = &sc->txq[i];
        memset(q->tfd, 0, sizeof(tfh_tfd) * TX_RING);
        memset(q->bc, 0, 2 * BC_TBL_GEN3);
        q->cur = q->done = q->queued = 0;
    }
    sc->txq_frames_ready = 0;
    sc->cmd_wait_idx = -1;
}

/* Each firmware section into DMA memory of its own; the context info lists
 * them: first the LMAC image, after the first separator the UMAC image,
 * after the paging separator the paging image. */
static int load_sections(iwl_softc *sc, ctxt_dram *dram)
{
    int part = 0, n[3] = { 0, 0, 0 };
    if (!sc->n_sec_dma)
        for (int i = 0; i < sc->fw.n_sec; i++) {
            iwl_fw_sec *s = &sc->fw.sec[i];
            if (s->offset == SEC_SEPARATOR_CPU || s->offset == SEC_SEPARATOR_PAGING) { sc->sec_dma[i] = NULL; continue; }
            u64 phys;
            void *p = iwl_os_dma_alloc(sc, s->len, &phys);
            if (!p) { ILOG("no memory for firmware section %d (%u bytes)\n", i, s->len); return -1; }
            memcpy(p, s->data, s->len);
            sc->sec_dma[i] = p;
            sc->sec_phys[i] = phys;
        }
    sc->n_sec_dma = sc->fw.n_sec;
    memset(dram, 0, sizeof *dram);
    for (int i = 0; i < sc->fw.n_sec; i++) {
        iwl_fw_sec *s = &sc->fw.sec[i];
        if (s->offset == SEC_SEPARATOR_CPU) { part = 1; continue; }
        if (s->offset == SEC_SEPARATOR_PAGING) { part = 2; continue; }
        if (n[part] >= 64) { ILOG("too many firmware sections\n"); return -1; }
        u64 phys = sc->sec_phys[i];
        if (part == 0) dram->lmac_img[n[0]++] = phys;
        else if (part == 1) dram->umac_img[n[1]++] = phys;
        else dram->virtual_img[n[2]++] = phys;
    }
    IDBG("firmware image: %d LMAC, %d UMAC, %d paging sections\n", n[0], n[1], n[2]);
    return 0;
}

static int ctxt_info_start(iwl_softc *sc)
{
    ctxt_info *c = sc->ctxt;
    memset(c, 0, sizeof *c);
    c->version.mac_id = (u16)sc->hw_rev;
    c->version.size = sizeof *c / 4;
    c->control.control_flags = CTXT_TFD_FORMAT_LONG | 9u << CTXT_RB_CB_SIZE_POS /* 2^9 RX buffers */ | CTXT_RB_SIZE_4K << CTXT_RB_SIZE_POS;
    c->rbd_cfg.free_rbd_addr = sc->rx_free_phys;
    c->rbd_cfg.used_rbd_addr = sc->rx_used_phys;
    c->rbd_cfg.status_wr_ptr = sc->rx_stat_phys;
    c->hcmd_cfg.cmd_queue_addr = sc->txq[0].tfd_phys;
    c->hcmd_cfg.cmd_queue_size = 8 - 3;                    /* log2(256 entries) - 3 */
    if (load_sections(sc, &c->dram) < 0) return -1;
    iwl_wr(sc, CSR_CTXT_INFO_BA, (u32)sc->ctxt_phys);
    iwl_wr(sc, CSR_CTXT_INFO_BA + 4, (u32)(sc->ctxt_phys >> 32));
    if (!iwl_nic_lock(sc)) return -1;
    iwl_write_prph(sc, UREG_CPU_INIT_RUN, 1);
    iwl_nic_unlock(sc);
    return 0;
}

static int ctxt_info_gen3_start(iwl_softc *sc)
{
    if (!sc->fw.iml || !sc->fw.iml_len) { ILOG("this firmware file has no image loader (IML) record: wrong file for an AX210-class card\n"); return -1; }
    if (!sc->iml_dma) {
        sc->iml_dma = iwl_os_dma_alloc(sc, sc->fw.iml_len, &sc->iml_phys);
        if (!sc->iml_dma) return -1;
        memcpy(sc->iml_dma, sc->fw.iml, sc->fw.iml_len);
    }
    prph_scratch *ps = sc->scratch;
    memset(ps, 0, sizeof *ps);
    ps->ctrl.version.mac_id = (u16)sc->hw_rev;
    ps->ctrl.version.size = sizeof *ps / 4;
    ps->ctrl.control.control_flags = PRPH_SCRATCH_RB_SIZE_4K | PRPH_SCRATCH_MTR_MODE | PRPH_MTR_FORMAT_256B;
    ps->ctrl.rbd_cfg.free_rbd_addr = sc->rx_free_phys;
    if (load_sections(sc, &ps->dram) < 0) return -1;
    ctxt_info_gen3 *c = sc->ctxt3;
    memset(c, 0, sizeof *c);
    c->prph_info_base_addr = sc->prph_info_phys;
    c->prph_scratch_base_addr = sc->scratch_phys;
    c->prph_scratch_size = sizeof *ps;
    c->cr_head_idx_arr_base_addr = sc->rx_stat_phys;
    c->tr_tail_idx_arr_base_addr = sc->prph_info_phys + 4096 / 2;
    c->cr_tail_idx_arr_base_addr = sc->prph_info_phys + 3 * 4096 / 4;
    c->mtr_base_addr = sc->txq[0].tfd_phys;
    c->mcr_base_addr = sc->rx_used_phys;
    c->mtr_size = 8 - 3;
    c->mcr_size = 9;
    iwl_wr(sc, CSR_CTXT_INFO_ADDR, (u32)sc->ctxt_phys);
    iwl_wr(sc, CSR_CTXT_INFO_ADDR + 4, (u32)(sc->ctxt_phys >> 32));
    iwl_wr(sc, CSR_IML_DATA_ADDR, (u32)sc->iml_phys);
    iwl_wr(sc, CSR_IML_DATA_ADDR + 4, (u32)(sc->iml_phys >> 32));
    iwl_wr(sc, CSR_IML_SIZE_ADDR, sc->fw.iml_len);
    setbits(sc, CSR_CTXT_INFO_BOOT_CTRL, CSR_AUTO_FUNC_BOOT_ENA);
    if (!iwl_nic_lock(sc)) return -1;
    iwl_write_prph(sc, UREG_CPU_INIT_RUN + sc->umac_prph_offset, 1);
    iwl_nic_unlock(sc);
    return 0;
}

int iwl_trans_start(iwl_softc *sc)
{
    sc->hw_rev = iwl_rd(sc, CSR_HW_REV);
    sc->hw_rf_id = iwl_rd(sc, CSR_HW_RF_ID);
    if (sc->hw_rev == 0xFFFFFFFF) { ILOG("the card does not answer (registers read as all ones)\n"); return -1; }
    sc->umac_prph_offset = sc->cfg->gen3 ? UMAC_PRPH_OFFSET_AX210 : 0;
    sc->prph_mask = sc->cfg->gen3 ? 0x00FFFFFF : 0x000FFFFF;
    if (alloc_rings(sc) < 0) { ILOG("no DMA memory for the rings\n"); return -1; }
    if (prepare_hw(sc) < 0) return -1;
    iwl_trans_stop(sc);
    if (prepare_hw(sc) < 0) return -1;
    setbits(sc, CSR_RESET, RESET_SW_RESET);
    iwl_os_sleep_ms(sc, 5);
    if (apm_init(sc) < 0) return -1;
    sc->rfkill = !(iwl_rd(sc, CSR_GP_CNTRL) & GP_HW_RF_KILL_SW);
    if (sc->rfkill) ILOG("the radio is switched off (hardware RF-kill)\n");
    nic_config(sc);
    /* this driver uses MSI / INTx (one cause register), not MSI-X */
    if (iwl_nic_lock(sc)) { iwl_write_prph(sc, UREG_CHICK + sc->umac_prph_offset, UREG_CHICK_MSI_ENABLE); iwl_nic_unlock(sc); }
    setbits(sc, CSR_MAC_SHADOW_REG_CTRL, 0x800FFFFF);
    reset_rings(sc);
    sc->alive = sc->init_complete = sc->fw_error = 0;
    sc->phy_active = sc->mac_active = sc->binding_active = sc->sta_active = sc->assoc = 0;
    iwl_wr(sc, CSR_INT, 0xFFFFFFFF);
    iwl_wr(sc, CSR_UCODE_DRV_GP1_CLR, 2);                  /* "rfkill" handshake bit */
    sc->started = 1;
    if (sc->irq_mode) iwl_wr(sc, CSR_INT_MASK, INT_ALL_USED);
    if ((sc->cfg->gen3 ? ctxt_info_gen3_start(sc) : ctxt_info_start(sc)) < 0) return -1;
    if (iwl_wait(sc, &sc->alive, 3000) < 0) {
        ILOG("the firmware did not come alive: CSR_INT %08x, GP_CNTRL %08x, HW_IF_CONFIG %08x, RESET %08x\n",
             iwl_rd(sc, CSR_INT), iwl_rd(sc, CSR_GP_CNTRL), iwl_rd(sc, CSR_HW_IF_CONFIG), iwl_rd(sc, CSR_RESET));
        iwl_dump_error(sc);
        return -1;
    }
    return 0;
}

/* ---- the RX ring --------------------------------------------------------------------- */
static void handle_packet(iwl_softc *sc, const iwl_rx_packet *pkt, int len)   /* len: header + data */
{
    u8 qid = pkt->hdr.qid, idx = pkt->hdr.idx;
    if (!(qid & SEQ_RX_FRAME) && (qid & 0x7F) == 0 && len >= 4 && pkt->hdr.code != CMD_TX) {
        /* the answer to a host command */
        iwl_txq *q = &sc->txq[0];
        q->done = (idx + 1) % TX_RING;
        if (q->queued) q->queued--;
        if (idx == sc->cmd_wait_idx) {
            int n = len - 4;
            if (n > (int)sizeof sc->cmd_resp) n = sizeof sc->cmd_resp;
            memcpy(sc->cmd_resp, pkt->data, (size_t)n);
            sc->cmd_resp_len = n;
            sc->cmd_failed = (pkt->hdr.group & CMD_FAILED_MSK) != 0;
            sc->cmd_done = 1;
            sc->cmd_wait_idx = -1;
            return;
        }
    }
    iwl_rx_notif(sc, pkt, len);
}

static void rx_ring(iwl_softc *sc)
{
    for (;;) {
        u32 hw = sc->cfg->gen3 ? (*(u16 *)sc->rx_stat & 0xFFF) : (((rb_status *)sc->rx_stat)->closed_rb_num & 0xFFF);
        hw &= RX_RING - 1;
        if ((u32)sc->rx_cur == hw) break;
        const u8 *buf = sc->rx_buf + (size_t)sc->rx_cur * RX_BUF;
        /* the cursor moves on before the packet is handled: handling may wait for a command and come back in here */
        while (sc->rx_off + 8 <= RX_BUF) {
            const iwl_rx_packet *pkt = (const iwl_rx_packet *)(buf + sc->rx_off);
            u32 lnf = pkt->len_n_flags, len = lnf & RX_PKT_SIZE_MASK;
            if (lnf == RX_PKT_INVALID || len < 4 || sc->rx_off + 4 + len > RX_BUF) break;
            int cur = sc->rx_cur;
            sc->rx_off += (4 + len + RX_PKT_ALIGN - 1) & ~(u32)(RX_PKT_ALIGN - 1);
            if (sc->cfg->gen3) sc->rx_off = RX_BUF;        /* AX210: one packet per buffer */
            handle_packet(sc, pkt, (int)len);
            if (sc->rx_cur != cur) goto next;              /* a nested call finished this buffer */
        }
        sc->rx_cur = (sc->rx_cur + 1) % RX_RING;
        sc->rx_off = 0;
    next:;
    }
    if (sc->service_depth == 1) {                          /* give the consumed buffers back (index: multiple of 8) */
        u32 w = (u32)(sc->rx_cur ? sc->rx_cur - 1 : RX_RING - 1) & ~7u;
        iwl_wr(sc, RFH_Q0_FRBDCB_WIDX_TRG, w);
    }
}

void iwl_trans_service(iwl_softc *sc)
{
    if (!sc->started || sc->dead) return;
    sc->service_depth++;
    u32 inta = iwl_rd(sc, CSR_INT);
    if (inta == 0xFFFFFFFF || (inta & 0xFFFFFFF0) == 0xA5A5A5A0) {
        ILOG("the card is gone (CSR_INT reads %08x)\n", inta);
        sc->dead = 1; sc->fw_error = 1;
        sc->service_depth--;
        return;
    }
    if (inta) {
        sc->intr_count++;
        iwl_wr(sc, CSR_INT, inta);
        u32 fh = iwl_rd(sc, CSR_FH_INT_STATUS);
        if (fh) iwl_wr(sc, CSR_FH_INT_STATUS, fh);
        if (inta & INT_ALIVE) {                            /* the firmware runs: (re)post the RX buffers */
            post_rx_buffers(sc);
            iwl_wr(sc, RFH_Q0_FRBDCB_WIDX_TRG, 8);
        }
        if (inta & INT_RF_KILL) {
            sc->rfkill = !(iwl_rd(sc, CSR_GP_CNTRL) & GP_HW_RF_KILL_SW);
            ILOG("RF-kill switch: radio %s\n", sc->rfkill ? "off" : "on");
        }
        if (inta & INT_CT_KILL) ILOG("critical temperature: the card shut its radio down\n");
    }
    rx_ring(sc);
    if ((inta & (INT_SW_ERR | INT_HW_ERR)) && !sc->fw_error) {
        sc->fw_error = 1;
        ILOG("%s error interrupt (CSR_INT %08x)\n", inta & INT_HW_ERR ? "hardware" : "firmware", inta);
        iwl_dump_error(sc);
    }
    if (sc->irq_mode && sc->service_depth == 1) iwl_wr(sc, CSR_INT_MASK, INT_ALL_USED);
    sc->service_depth--;
}

int iwl_wait(iwl_softc *sc, int *flag, int ms)
{
    for (int t = 0; t <= ms; t++) {
        iwl_trans_service(sc);
        if (*flag) return 0;
        if (sc->fw_error || sc->dead) return -1;
        iwl_os_sleep_ms(sc, 1);
    }
    return -1;
}

/* ---- host commands ---------------------------------------------------------------------- */
int iwl_cmd(iwl_softc *sc, u32 id, const void *data, int len, void *resp, int resp_max)
{
    iwl_txq *q = &sc->txq[0];
    if (sc->fw_error || sc->dead || !sc->alive) return -1;
    int wide = (id >> 8) != 0, hl = wide ? 8 : 4;
    if (hl + len > TXQ_SLOT || q->queued >= TX_RING - 2) { ILOG("command %03x: too long or queue full\n", id); return -1; }
    int idx = q->cur;
    u8 *b = q->buf + (size_t)idx * TXQ_SLOT;
    u64 phys = q->buf_phys + (u64)idx * TXQ_SLOT;
    memset(b, 0, FIRST_TB);
    if (wide) {
        iwl_cmd_hdr_wide *h = (iwl_cmd_hdr_wide *)b;
        h->code = (u8)id; h->group = (u8)(id >> 8); h->idx = (u8)idx; h->qid = 0; h->length = (u16)len; h->rsvd = 0; h->version = 0;
    } else {
        iwl_cmd_hdr *h = (iwl_cmd_hdr *)b;
        h->code = (u8)id; h->group = 0; h->idx = (u8)idx; h->qid = 0;
    }
    if (len) memcpy(b + hl, data, (size_t)len);
    tfh_tfd *t = &q->tfd[idx];
    memset(t, 0, sizeof *t);
    int total = hl + len;
    t->tb[0].len = (u16)(total < FIRST_TB ? total : FIRST_TB);
    t->tb[0].addr = phys;
    t->num_tbs = 1;
    if (total > FIRST_TB) { t->tb[1].len = (u16)(total - FIRST_TB); t->tb[1].addr = phys + FIRST_TB; t->num_tbs = 2; }
    sc->cmd_wait_idx = idx; sc->cmd_wait_id = id; sc->cmd_done = 0; sc->cmd_failed = 0; sc->cmd_resp_len = 0;
    sc->last_cmd_id = id; sc->last_cmd_len = len; sc->cmds_sent++;
    q->cur = (idx + 1) % TX_RING;
    q->queued++;
    iwl_wr(sc, HBUS_TARG_WRPTR, 0u << 16 | (u32)q->cur);
    IDBG("command %03x (%d bytes)\n", id, len);
    if (iwl_wait(sc, &sc->cmd_done, 2000) < 0) {
        if (!sc->fw_error) { ILOG("command %03x (%d bytes): no answer in 2 s\n", id, len); iwl_dump_error(sc); }
        else ILOG("command %03x (%d bytes): the firmware stopped with an error instead of answering\n", id, len);
        sc->cmd_wait_idx = -1;
        return -1;
    }
    if (sc->cmd_failed) { ILOG("command %03x (%d bytes): rejected by the firmware\n", id, len); return -2; }
    int n = sc->cmd_resp_len < resp_max ? sc->cmd_resp_len : resp_max;
    if (resp && n > 0) memcpy(resp, sc->cmd_resp, (size_t)n);
    return sc->cmd_resp_len;
}

/* a command whose answer is one status word */
int iwl_cmd_status(iwl_softc *sc, u32 id, const void *data, int len, u32 *status)
{
    u32 st = 0;
    int n = iwl_cmd(sc, id, data, len, &st, 4);
    if (n < 0) return n;
    if (status) *status = n >= 4 ? st : 0;
    return 0;
}

/* ---- the frame queue ------------------------------------------------------------------------ */
int iwl_txq_enable(iwl_softc *sc, int sta_id, int tid)
{
    iwl_txq *q = &sc->txq[1];
    tx_queue_cfg_rsp rsp;
    int n, ver = iwl_fw_cmd_ver(&sc->fw, CMD_SCD_QUEUE_CONFIG);
    memset(q->tfd, 0, sizeof(tfh_tfd) * TX_RING);
    q->cur = q->done = q->queued = 0;
    if (ver == 0 || ver == CMD_VER_UNKNOWN) {
        tx_queue_cfg_cmd c = { (u8)sta_id, (u8)tid, 1 /* enable */, 8 - 3, q->bc_phys, q->tfd_phys };
        n = iwl_cmd(sc, CMD_SCD_QUEUE_CFG, &c, sizeof c, &rsp, sizeof rsp);
    } else if (ver == 3) {
        scd_queue_cfg_cmd c;
        memset(&c, 0, sizeof c);
        c.operation = 0;                                   /* add */
        c.sta_mask = 1u << sta_id; c.tid = (u8)tid; c.cb_size = 8 - 3;
        c.bc_dram_addr = q->bc_phys; c.tfdq_dram_addr = q->tfd_phys;
        n = iwl_cmd(sc, CMD_SCD_QUEUE_CONFIG, &c, sizeof c, &rsp, sizeof rsp);
    } else { ILOG("TX queue configuration command version %d is not supported by this driver\n", ver); return -1; }
    if (n < (int)sizeof rsp) { ILOG("TX queue configuration failed (answer %d bytes)\n", n); return -1; }
    q->qid = rsp.queue_number;
    if (q->qid != 1) ILOG("note: the firmware gave us TX queue %d (expected 1)\n", q->qid);
    sc->txq_frames_ready = 1;
    return 0;
}

static u32 lowest_rate(iwl_softc *sc)
{
    u32 ant = (sc->valid_tx & 1) ? 1u << 14 : 2u << 14;
    if (sc->band == 0) return sc->rate_v2 ? (0u << 8 | 0 | ant) : (10 | 1u << 9 | ant);    /* CCK 1 Mb/s */
    return sc->rate_v2 ? (1u << 8 | 0 | ant) : (13 | ant);                                    /* OFDM 6 Mb/s */
}

int iwl_tx_frame(iwl_softc *sc, const u8 *frame, int len, u32 flags)
{
    iwl_txq *q = &sc->txq[1];
    int hdrlen = wifi_hdrlen(frame, len);
    if (hdrlen < 0 || !sc->txq_frames_ready || sc->fw_error || sc->dead) return -1;
    NET_LOCK();
    if (q->queued >= TX_RING - 8 || len > TXQ_SLOT - 128) { NET_UNLOCK(); return -1; }
    int idx = q->cur;
    u8 *b = q->buf + (size_t)idx * TXQ_SLOT;
    u64 phys = q->buf_phys + (u64)idx * TXQ_SLOT;
    iwl_cmd_hdr *h = (iwl_cmd_hdr *)b;
    h->code = CMD_TX; h->group = 0; h->idx = (u8)idx; h->qid = (u8)q->qid;
    int pad = (4 - (hdrlen & 3)) & 3, cmdsz;
    u16 fc = le16(frame);
    int data = (fc & FC_TYPE_MASK) == FC_TYPE_DATA;
    u32 tflags = TX_FLAGS_ENCRYPT_DIS, rate = 0;           /* encryption is done by the 802.11 stack */
    if (!data || (flags & (WIFI_TX_EAPOL | WIFI_TX_MGMT)) || (frame[4] & 1) || !sc->assoc) { tflags |= TX_FLAGS_CMD_RATE; rate = lowest_rate(sc); }
    u32 offload = TX_OFFLD_MH_SIZE(hdrlen / 2) | (pad ? TX_OFFLD_PAD : 0);
    if (sc->tx_gen3_cmd) {
        tx_cmd_gen3 *t = (tx_cmd_gen3 *)(b + 4);
        memset(t, 0, sizeof *t);
        t->len = (u16)len; t->flags = (u16)tflags; t->offload_assist = offload; t->rate_n_flags = rate;
        cmdsz = sizeof *t;
    } else {
        tx_cmd_gen2 *t = (tx_cmd_gen2 *)(b + 4);
        memset(t, 0, sizeof *t);
        t->len = (u16)len; t->flags = tflags; t->offload_assist = (u16)offload; t->rate_n_flags = rate;
        cmdsz = sizeof *t;
    }
    u8 *p = b + 4 + cmdsz;
    memcpy(p, frame, (size_t)hdrlen);
    memset(p + hdrlen, 0, (size_t)pad);
    int first = 4 + cmdsz + hdrlen + pad, payload = len - hdrlen;
    memcpy(b + first, frame + hdrlen, (size_t)payload);
    tfh_tfd *t = &q->tfd[idx];
    memset(t, 0, sizeof *t);
    t->tb[0].len = FIRST_TB; t->tb[0].addr = phys;
    t->tb[1].len = (u16)(first - FIRST_TB); t->tb[1].addr = phys + FIRST_TB;
    t->num_tbs = 2;
    if (payload) { t->tb[2].len = (u16)payload; t->tb[2].addr = phys + (u64)first; t->num_tbs = 3; }
    /* byte-count table: what the scheduler needs to know about this TFD */
    int chunks = (2 + t->num_tbs * (int)sizeof(tfh_tb) + 63) / 64 - 1;
    if (sc->cfg->gen3) q->bc[idx] = (u16)(len | chunks << 14);
    else q->bc[idx] = (u16)((len + 3) / 4 | chunks << 12);
    q->cur = (idx + 1) % TX_RING;
    q->queued++;
    sc->tx_frames++;
    iwl_wr(sc, HBUS_TARG_WRPTR, (u32)q->qid << 16 | (u32)q->cur);
    NET_UNLOCK();
    return 0;
}

/* ---- diagnostics -------------------------------------------------------------------------- */
void iwl_dump_error(iwl_softc *sc)
{
    u32 t[24];
    ILOG("---- firmware error report (send these lines when reporting a problem) ----\n");
    ILOG("card %s, PCI %04x, HW_REV %08x, RF_ID %08x, firmware %s \"%s\"\n", sc->cfg->name, sc->cfg->device, sc->hw_rev, sc->hw_rf_id, sc->fw.name, sc->fw.version);
    ILOG("last command %03x (%d bytes), %d commands sent, %u frames sent, %u received, %u interrupts\n",
         sc->last_cmd_id, sc->last_cmd_len, sc->cmds_sent, sc->tx_frames, sc->rx_frames, sc->intr_count);
    ILOG("CSR: INT %08x MASK %08x FH_INT %08x GP_CNTRL %08x RESET %08x HW_IF %08x\n", iwl_rd(sc, CSR_INT), iwl_rd(sc, CSR_INT_MASK),
         iwl_rd(sc, CSR_FH_INT_STATUS), iwl_rd(sc, CSR_GP_CNTRL), iwl_rd(sc, CSR_RESET), iwl_rd(sc, CSR_HW_IF_CONFIG));
    for (int k = 0; k < 2; k++) {
        u32 a = k ? sc->umac_error_tbl : sc->error_tbl[0];
        if (!a) a = k ? sc->fw.umac_error_tbl : sc->fw.lmac_error_tbl;
        if (!a) { ILOG("%s error table: address unknown (the firmware never came alive)\n", k ? "UMAC" : "LMAC"); continue; }
        if (iwl_read_mem(sc, a, t, 24) < 0) { ILOG("%s error table at %08x: cannot be read\n", k ? "UMAC" : "LMAC", a); continue; }
        ILOG("%s error table at %08x: valid %u, error id %08x%s\n", k ? "UMAC" : "LMAC", a, t[0], t[1],
             t[1] == 0x34 ? " (soft assert / unknown command)" : t[1] == 0x38 ? " (bad command)" : t[1] == 0x39 ? " (bad command parameter)" : "");
        for (int i = 0; i < 24; i += 6)
            ILOG("  +%02x: %08x %08x %08x %08x %08x %08x\n", i * 4, t[i], t[i + 1], t[i + 2], t[i + 3], t[i + 4], t[i + 5]);
    }
    ILOG("---- end of the firmware error report ----\n");
}
