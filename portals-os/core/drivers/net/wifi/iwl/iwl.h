/*
 * iwl.h - Portals' driver for Intel Wi-Fi cards that run the "MVM" firmware
 * over the second- and third-generation PCIe transport:
 *     AX200 (discrete), AX201 (CNVi)        "22000 family", context info
 *     AX210 (discrete), AX211 (CNVi)        "AX210 family", context info gen3
 *
 * Written for Portals from the hardware/firmware interface (register
 * offsets, ring and command layouts); see README.md in this folder for
 * where each part of that knowledge comes from, how sure we are of it, and
 * what has (not) been tested. The firmware (iwlwifi-*.ucode) is Intel's and
 * is loaded from C:\PORTALS\FIRMWARE
 * (C:\PORTALS\SYSTEM\FIRMWARE is accepted too); the user supplies it.
 *
 * All multi-byte fields are little-endian, like the CPU, so the structures
 * below are used as they are.
 *
 * ************************************************************************
 * UNTESTED ON HARDWARE. This driver has only ever talked to the simulated
 * card of tests/net/wifi/iwlsim.c, which was written from the same
 * understanding of the firmware interface - it cannot catch a fact both
 * got wrong. Expect the first start on a real card to stop somewhere;
 * README.md says what to send back.
 * ************************************************************************
 */
#ifndef PORTALS_IWL_H
#define PORTALS_IWL_H

#include "../../../../net/wifi/ieee80211.h"

#ifdef NET_HOST
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32;
#endif
#define PK __attribute__((packed))

/* ---- CSR: control and status registers (BAR 0) ---------------------------- */
#define CSR_HW_IF_CONFIG     0x000
#define CSR_INT_COALESCING   0x004
#define CSR_INT              0x008
#define CSR_INT_MASK         0x00C
#define CSR_FH_INT_STATUS    0x010
#define CSR_GPIO_IN          0x018
#define CSR_RESET            0x020
#define CSR_GP_CNTRL         0x024
#define CSR_HW_REV           0x028
#define CSR_CTXT_INFO_BA     0x040       /* gen2: address of the context info (64 bit) */
#define CSR_UCODE_DRV_GP1_CLR 0x05C
#define CSR_HW_RF_ID         0x09C
#define CSR_MAC_SHADOW_REG_CTRL 0x0A8
#define CSR_GIO_CHICKEN_BITS 0x100
#define CSR_CTXT_INFO_ADDR   0x118       /* gen3 */
#define CSR_IML_DATA_ADDR    0x120
#define CSR_IML_SIZE_ADDR    0x128
#define CSR_DBG_HPET_MEM     0x240
#define CSR_MAC_ADDR_BASE    0x380       /* +0 / +4 OTP, +8 / +12 strap (AX210: base 0x30) */
#define CSR_CTXT_INFO_BOOT_CTRL 0x000    /* gen3 (same offset as HW_IF_CONFIG) */
#define CSR_AUTO_FUNC_BOOT_ENA  (1u << 1)
#define CSR_AUTO_FUNC_INIT      (1u << 7)

#define HW_IF_HAP_WAKE_L1A   0x00080000
#define HW_IF_NIC_READY      0x00400000
#define HW_IF_PREPARE_DONE   0x02000000
#define HW_IF_PREPARE        0x08000000

#define INT_ALIVE       (1u << 0)
#define INT_WAKEUP      (1u << 1)
#define INT_SW_RX       (1u << 3)
#define INT_CT_KILL     (1u << 6)
#define INT_RF_KILL     (1u << 7)
#define INT_SW_ERR      (1u << 25)
#define INT_SCD         (1u << 26)
#define INT_FH_TX       (1u << 27)
#define INT_RX_PERIODIC (1u << 28)
#define INT_HW_ERR      (1u << 29)
#define INT_FH_RX       (1u << 31)
#define INT_ALL_USED    (INT_ALIVE | INT_WAKEUP | INT_SW_RX | INT_CT_KILL | INT_RF_KILL | INT_SW_ERR | INT_SCD | INT_FH_TX | INT_RX_PERIODIC | INT_HW_ERR | INT_FH_RX)

#define RESET_SW_RESET        0x00000080
#define RESET_MASTER_DISABLED 0x00000100
#define RESET_STOP_MASTER     0x00000200

#define GP_MAC_CLOCK_READY  0x00000001
#define GP_INIT_DONE        0x00000004
#define GP_MAC_ACCESS_REQ   0x00000008
#define GP_GOING_TO_SLEEP   0x00000010
#define GP_HW_RF_KILL_SW    0x08000000   /* 1: the radio is allowed */

#define GIO_L1A_NO_L0S_RX       0x00800000
#define GIO_DIS_L0S_EXIT_TIMER  0x20000000

/* indirect access */
#define HBUS_TARG_MEM_RADDR  0x40C
#define HBUS_TARG_MEM_RDAT   0x41C
#define HBUS_TARG_PRPH_WADDR 0x444
#define HBUS_TARG_PRPH_RADDR 0x448
#define HBUS_TARG_PRPH_WDAT  0x44C
#define HBUS_TARG_PRPH_RDAT  0x450
#define HBUS_TARG_WRPTR      0x460       /* TX write pointer: queue << 16 | index */
#define RFH_Q0_FRBDCB_WIDX_TRG 0x1C80    /* RX: free-buffer ring write index */

/* periphery registers (through HBUS_TARG_PRPH_*) */
#define UREG_CHICK              0xA05C00
#define UREG_CHICK_MSI_ENABLE   (1u << 24)
#define UREG_DOORBELL_TO_ISR6   0xA05C04
#define UREG_DOORBELL_PNVM      (1u << 20)
#define UREG_CPU_INIT_RUN       0xA05C44
#define UMAC_PRPH_OFFSET_AX210  0x300000

/* ---- firmware file (TLV) ---------------------------------------------------- */
#define FW_MAGIC 0x0A4C5749
#define TLV_SEC_RT 19
#define TLV_DEF_CALIB 22
#define TLV_PHY_SKU 23
#define TLV_SECURE_SEC_RT 24
#define TLV_NUM_OF_CPU 27
#define TLV_API_CHANGES 29
#define TLV_CAPABILITIES 30
#define TLV_N_SCAN_CHANNELS 31
#define TLV_FW_VERSION 36
#define TLV_CMD_VERSIONS 48
#define TLV_IML 52
#define TLV_UMAC_DEBUG_ADDRS 54
#define TLV_LMAC_DEBUG_ADDRS 55
#define TLV_HW_TYPE 58
#define TLV_PNVM_SKU 64
#define TLV_PNVM_VERSION 62
#define SEC_SEPARATOR_CPU 0xFFFFCCCC
#define SEC_SEPARATOR_PAGING 0xAAAABBBB
#define IWL_MAX_SECTIONS 64
#define CAPA_UMAC_SCAN 2
#define CAPA_DQA 12
#define CAPA_TLC_OFFLOAD 43
#define CAPA_DYNAMIC_QUOTA 44
#define CAPA_ULTRA_HB 48
#define CAPA_SESSION_PROT 54
#define API_SMART_FIFO_OFFLOAD 68
#define CMD_VER_UNKNOWN 99

typedef struct { u32 offset; const u8 *data; u32 len; } iwl_fw_sec;
typedef struct iwl_fw {
    u8 *file; u32 file_len;                   /* the whole .ucode file (kept: sections point into it) */
    char name[64], version[72];
    u32 ver;
    iwl_fw_sec sec[IWL_MAX_SECTIONS]; int n_sec;       /* in file order, separators included */
    const u8 *iml; u32 iml_len;
    u32 phy_config; int have_phy_config;
    u32 capa[4], api[4];
    u32 n_scan_channels;
    struct { u8 cmd, group, cmd_ver, notif_ver; } vers[256]; int n_vers;
    u32 umac_error_tbl, lmac_error_tbl;
} iwl_fw;

/* ---- rings ---------------------------------------------------------------------- */
#define RX_RING   512
#define RX_BUF    4096
#define TX_RING   256
#define TFH_TBS   25
#define FIRST_TB  20
#define BC_TBL_GEN2 (256 + 64)
#define BC_TBL_GEN3 1024

typedef struct { u16 len; u64 addr; } PK tfh_tb;
typedef struct { u16 num_tbs; tfh_tb tb[TFH_TBS]; u32 pad; } PK tfh_tfd;        /* 256 bytes */
typedef struct { u16 rbid; u16 rsvd[3]; u64 addr; } PK rx_transfer_desc;        /* gen3 free ring */
typedef struct { u32 rsvd; u16 rbid; u8 flags; u8 rsvd2[25]; } PK rx_completion_desc;   /* gen3 used ring */
typedef struct { u16 closed_rb_num, closed_fr_num, finished_rb_num, finished_fr_num; u32 unused; } PK rb_status;

typedef struct iwl_txq {
    int qid;
    tfh_tfd *tfd; u64 tfd_phys;
    u16 *bc; u64 bc_phys;
    u8 *buf; u64 buf_phys;            /* TX_RING slots of TXQ_SLOT bytes: command or TX command + frame */
    int cur, done, queued;            /* write index, completed index */
} iwl_txq;
#define TXQ_SLOT 4096

/* ---- context info (how the firmware image and the rings are handed over) --------- */
typedef struct { u64 umac_img[64], lmac_img[64], virtual_img[64]; } PK ctxt_dram;
typedef struct {
    struct { u16 mac_id, version, size, rsvd; } PK version;
    struct { u32 control_flags, rsvd; } PK control;
    u64 rsvd0;
    struct { u64 free_rbd_addr, used_rbd_addr, status_wr_ptr; } PK rbd_cfg;
    struct { u64 cmd_queue_addr; u8 cmd_queue_size; u8 rsvd[7]; } PK hcmd_cfg;
    u32 rsvd1[4];
    struct { u64 core_dump_addr; u32 core_dump_size, rsvd; } PK dump_cfg;
    struct { u64 early_debug_addr; u32 early_debug_size, rsvd; } PK edbg_cfg;
    struct { u64 platform_nvm_addr; u32 platform_nvm_size, rsvd; } PK pnvm_cfg;
    u32 rsvd2[16];
    ctxt_dram dram;
    u32 rsvd3[16];
} PK ctxt_info;
#define CTXT_TFD_FORMAT_LONG (1u << 8)
#define CTXT_RB_CB_SIZE_POS 4
#define CTXT_RB_SIZE_POS 9
#define CTXT_RB_SIZE_4K 0x4

typedef struct {
    struct {
        struct { u16 mac_id, version, size, rsvd; } PK version;
        struct { u32 control_flags, rsvd; } PK control;
        struct { u64 pnvm_base_addr; u32 pnvm_size, rsvd; } PK pnvm_cfg;
        struct { u64 hwm_base_addr; u32 hwm_size, debug_token_config; } PK hwm_cfg;
        struct { u64 free_rbd_addr; u32 rsvd; } PK rbd_cfg;
        struct { u64 base_addr; u32 size, rsvd; } PK reduce_power_cfg;
    } PK ctrl;
    u32 rsvd[12];
    ctxt_dram dram;
} PK prph_scratch;
#define PRPH_SCRATCH_RB_SIZE_4K (1u << 16)
#define PRPH_SCRATCH_MTR_MODE   (1u << 17)
#define PRPH_MTR_FORMAT_256B    0xC0000

typedef struct {
    u16 version, size; u32 config;
    u64 prph_info_base_addr, cr_head_idx_arr_base_addr, tr_tail_idx_arr_base_addr, cr_tail_idx_arr_base_addr, tr_head_idx_arr_base_addr;
    u16 cr_idx_arr_size, tr_idx_arr_size;
    u64 mtr_base_addr, mcr_base_addr;
    u16 mtr_size, mcr_size, mtr_doorbell_vec, mcr_doorbell_vec, mtr_msi_vec, mcr_msi_vec;
    u8  mtr_opt_header_size, mtr_opt_footer_size, mcr_opt_header_size, mcr_opt_footer_size;
    u16 msg_rings_ctrl_flags, prph_info_msi_vec;
    u64 prph_scratch_base_addr; u32 prph_scratch_size, rsvd;
} PK ctxt_info_gen3;

/* ---- host commands ----------------------------------------------------------------- */
#define GRP_LEGACY 0
#define GRP_LONG 1
#define GRP_SYSTEM 2
#define GRP_MAC_CONF 3
#define GRP_PHY_OPS 4
#define GRP_DATA_PATH 5
#define GRP_REGULATORY 0xC
#define WIDE(grp, cmd) ((u32)(grp) << 8 | (cmd))
/* legacy group */
#define CMD_ALIVE 0x01
#define CMD_REPLY_ERROR 0x02
#define CMD_INIT_COMPLETE 0x04
#define CMD_PHY_CONTEXT 0x08
#define CMD_SCAN_CFG 0x0C
#define CMD_SCAN_REQ_UMAC 0x0D
#define CMD_SCAN_ABORT_UMAC 0x0E
#define CMD_SCAN_COMPLETE_UMAC 0x0F
#define CMD_ADD_STA_KEY 0x17
#define CMD_ADD_STA 0x18
#define CMD_REMOVE_STA 0x19
#define CMD_TX 0x1C
#define CMD_SCD_QUEUE_CFG 0x1D
#define CMD_TXPATH_FLUSH 0x1E
#define CMD_MAC_CONTEXT 0x28
#define CMD_BINDING 0x2B
#define CMD_TIME_QUOTA 0x2C
#define CMD_PHY_CONFIGURATION 0x6A
#define CMD_POWER_TABLE 0x77
#define CMD_TX_ANT_CONFIGURATION 0x98
#define CMD_BT_CONFIG 0x9B
#define CMD_STATISTICS_NOTIF 0x9D
#define CMD_CARD_STATE_NOTIF 0xA1
#define CMD_MISSED_BEACONS 0xA2
#define CMD_MAC_PM_POWER_TABLE 0xA9
#define CMD_RX_PHY 0xC0
#define CMD_RX_MPDU 0xC1
#define CMD_MCC_UPDATE 0xC8
#define CMD_MCAST_FILTER 0xD0
#define CMD_BEACON_FILTERING 0xD2
#define CMD_DEBUG_LOG_MSG 0xF7
/* wide */
#define CMD_SOC_CONFIGURATION WIDE(GRP_SYSTEM, 0x01)
#define CMD_INIT_EXTENDED_CFG WIDE(GRP_SYSTEM, 0x03)
#define CMD_SESSION_PROTECTION WIDE(GRP_MAC_CONF, 0x05)
#define CMD_SESSION_PROTECTION_NOTIF WIDE(GRP_MAC_CONF, 0xFB)
#define CMD_DQA_ENABLE WIDE(GRP_DATA_PATH, 0x00)
#define CMD_RLC_CONFIG WIDE(GRP_DATA_PATH, 0x08)
#define CMD_TLC_MNG_CONFIG WIDE(GRP_DATA_PATH, 0x0F)
#define CMD_SCD_QUEUE_CONFIG WIDE(GRP_DATA_PATH, 0x17)
#define CMD_TLC_MNG_UPDATE_NOTIF WIDE(GRP_DATA_PATH, 0xF7)
#define CMD_NVM_ACCESS_COMPLETE WIDE(GRP_REGULATORY, 0x00)
#define CMD_NVM_GET_INFO WIDE(GRP_REGULATORY, 0x02)
#define CMD_PNVM_INIT_COMPLETE WIDE(GRP_REGULATORY, 0xFE)

typedef struct { u8 code, group, idx, qid; } PK iwl_cmd_hdr;                   /* group is "flags" in old commands */
typedef struct { u8 code, group, idx, qid; u16 length; u8 rsvd, version; } PK iwl_cmd_hdr_wide;
typedef struct { u32 len_n_flags; iwl_cmd_hdr hdr; u8 data[]; } PK iwl_rx_packet;
#define RX_PKT_SIZE_MASK 0x00003FFF
#define RX_PKT_INVALID   0x55550000
#define RX_PKT_ALIGN     0x40
#define CMD_FAILED_MSK   0x40
#define SEQ_RX_FRAME     0x80             /* qid bit: not an answer to a host command */

typedef struct { u32 error_event_table_ptr, log_event_table_ptr, cpu_register_ptr, dbgm_config_ptr, alive_counter_ptr, scd_base_ptr, st_fwrd_addr, st_fwrd_size; } PK lmac_dbg;
typedef struct { u32 ucode_major, ucode_minor; u8 ver_subtype, ver_type, mac, opt; u32 timestamp; lmac_dbg dbg; } PK lmac_alive;
typedef struct { u32 umac_major, umac_minor; struct { u32 error_info_addr, dbg_print_buff_addr; } PK dbg; } PK umac_alive;
typedef struct { u16 status, flags; lmac_alive lmac[2]; umac_alive umac; u32 sku_id[3]; } PK alive_resp;   /* v5; v4 ends before sku_id */
#define ALIVE_STATUS_OK 0xCAFE

typedef struct { u8 sta_id, tid; u16 flags; u32 cb_size; u64 byte_cnt_addr, tfdq_addr; } PK tx_queue_cfg_cmd;
typedef struct { u16 queue_number, flags, write_pointer, rsvd; } PK tx_queue_cfg_rsp;
typedef struct { u32 operation; u32 sta_mask; u8 tid; u8 rsvd[3]; u32 flags, cb_size; u64 bc_dram_addr, tfdq_dram_addr; } PK scd_queue_cfg_cmd;   /* v3, "add" */

typedef struct {
    struct { u32 flags; u16 nvm_version; u8 board_type, n_hw_addrs; } PK general;
    u32 mac_sku_flags;
    struct { u32 tx_chains, rx_chains; } PK phy;
    struct { u32 lar_enabled, n_channels; u32 channel_profile[110]; } PK regulatory;
} PK nvm_get_info_rsp;
#define NVM_SKU_BAND_24 (1u << 0)
#define NVM_SKU_BAND_52 (1u << 1)
#define NVM_SKU_11N     (1u << 2)
#define NVM_SKU_11AC    (1u << 3)
#define NVM_SKU_11AX    (1u << 4)
#define NVM_CHAN_VALID  (1u << 0)
#define NVM_CHAN_ACTIVE (1u << 3)
#define NVM_CHAN_RADAR  (1u << 4)

#define CTXT_ADD 1
#define CTXT_MODIFY 2
#define CTXT_REMOVE 3
typedef struct { u8 band, channel, width, ctrl_pos; } PK chan_info_v1;
typedef struct { u32 channel; u8 band, width, ctrl_pos, rsvd; } PK chan_info;
typedef struct { u32 id_and_color, action; chan_info_v1 ci; u32 lmac_id, rxchain_info, dsp_cfg_flags, rsvd; } PK phy_ctx_cmd;
typedef struct { u32 id_and_color, action; chan_info ci; u32 lmac_id, rxchain_info, dsp_cfg_flags, rsvd; } PK phy_ctx_cmd_uhb;
#define PHY_BAND_5 0
#define PHY_BAND_24 1
typedef struct { u32 phy_id; u32 rx_chain_info, rsvd0; u32 sad_a, sad_b, mac_id, rsvd1; u8 flags, rsvd2[3]; } PK rlc_config_cmd;

typedef struct { u16 cw_min, cw_max; u8 aifsn, fifos_mask; u16 edca_txop; } PK ac_qos;
typedef struct {
    u32 id_and_color, action, mac_type, tsf_id;
    u8 node_addr[6]; u16 rsvd0; u8 bssid_addr[6]; u16 rsvd1;
    u32 cck_rates, ofdm_rates, protection_flags, cck_short_preamble, short_slot, filter_flags, qos_flags;
    ac_qos ac[5];
    struct { u32 is_assoc, dtim_time; u64 dtim_tsf; u32 bi, rsvd, dtim_interval, data_policy, listen_interval, assoc_id, assoc_beacon_arrive_time; } PK sta;
    u32 p2p_ctwin;                            /* the union's largest member (P2P client) is 4 bytes longer */
} PK mac_ctx_cmd;
#define MAC_TYPE_BSS_STA 5
#define MAC_FILTER_IN_PROMISC (1u << 0)
#define MAC_FILTER_IN_CONTROL_AND_MGMT (1u << 1)
#define MAC_FILTER_ACCEPT_GRP (1u << 2)
#define MAC_FILTER_IN_BEACON (1u << 6)
#define MAC_FILTER_IN_PROBE_REQUEST (1u << 12)

typedef struct { u32 id_and_color, action, macs[3], phy, lmac_id; } PK binding_cmd;
typedef struct { struct { u32 id_and_color, quota, max_duration; } PK q[4]; } PK time_quota_cmd;
typedef struct {
    u8 add_modify, awake_acs; u16 tid_disable_tx; u32 mac_id_n_color; u8 addr[6]; u16 rsvd2;
    u8 sta_id, modify_mask; u16 rsvd3; u32 station_flags, station_flags_msk;
    u8 add_immediate_ba_tid, remove_immediate_ba_tid; u16 add_immediate_ba_ssn, sleep_tx_count;
    u8 sleep_state_flags, station_type; u16 assoc_id, beamform_flags; u32 tfd_queue_msk; u16 rx_ba_window; u8 sp_length, uapsd_acs;
} PK add_sta_cmd;
typedef struct { u8 sta_id; u8 rsvd[3]; } PK rm_sta_cmd;
#define STA_FLG_FAT_EN_MSK (3u << 26)
#define STA_FLG_MIMO_EN_MSK (3u << 28)
#define STA_FLG_MIMO_EN_MIMO2 (1u << 28)
typedef struct { u32 id_and_color, action, conf_id, duration_tu, repetition_count, interval; } PK session_prot_cmd;
typedef struct { u8 filter_own, port_id, count, pass_all; u8 bssid[6]; u8 rsvd[2]; } PK mcast_filter_cmd;
typedef struct {
    u32 id_and_color; u16 flags, keep_alive_seconds; u32 rx_data_timeout, tx_data_timeout, rx_data_timeout_uapsd, tx_data_timeout_uapsd;
    u8 lprx_rssi_threshold, skip_dtim_periods; u16 snooze_interval, snooze_window;
    u8 snooze_step, qndp_tid, uapsd_ac_flags, uapsd_max_sp, heavy_tx_thld_packets, heavy_rx_thld_packets, heavy_tx_thld_percentage, heavy_rx_thld_percentage, limited_ps_threshold, rsvd;
} PK mac_power_cmd;
typedef struct { u8 sta_id, rsvd1[3], max_ch_width, mode, chains, amsdu; u16 flags, non_ht_rates, ht_rates[2][2], max_mpdu_len; u8 sgi_ch_width_supp, rsvd2; u32 max_tx_op; } PK tlc_config_v3;
typedef struct { u8 sta_id, rsvd1[3], max_ch_width, mode, chains, sgi_ch_width_supp; u16 flags, non_ht_rates, ht_rates[2][3], max_mpdu_len, max_tx_op; } PK tlc_config_v4;

/* TX */
typedef struct { u16 len, offload_assist; u32 flags; u8 dram_info[8]; u32 rate_n_flags; } PK tx_cmd_gen2;        /* then the 802.11 header */
typedef struct { u16 len, flags; u32 offload_assist; u8 dram_info[8]; u32 rate_n_flags; u8 rsvd[8]; } PK tx_cmd_gen3;
#define TX_FLAGS_CMD_RATE (1u << 0)
#define TX_FLAGS_ENCRYPT_DIS (1u << 1)
#define TX_FLAGS_HIGH_PRI (1u << 2)
#define TX_OFFLD_PAD (1u << 13)
#define TX_OFFLD_MH_SIZE(x) ((u32)(x) << 8)
#define TX_STATUS_MSK 0xFF
#define TX_STATUS_SUCCESS 1
#define TX_STATUS_DIRECT_DONE 2

/* RX */
typedef struct {
    u16 mpdu_len; u8 mac_flags1, mac_flags2, amsdu_info; u16 phy_info; u8 mac_phy_idx; u16 raw_csum, l3l4_flags; u32 status, reorder_data;
    union {
        struct { u32 rss_hash, filter_match, rate_n_flags; u8 energy_a, energy_b, channel, mac_context; u32 gp2_on_air_rise, tsf0, tsf1; } PK v1;
        struct { u32 filter_match, rss_hash, partial_hash; u16 raw_xsum, rsvd_xsum; u32 rate_n_flags; u8 energy_a, energy_b, channel, mac_context; u32 gp2_on_air_rise, tsf0, tsf1, rsvd[2]; } PK v3;
    };
} PK rx_mpdu_desc;
#define RX_DESC_SIZE_V1 48
#define RX_DESC_SIZE_V3 64
#define RX_MPDU_STATUS_CRC_OK (1u << 0)
#define RX_MPDU_STATUS_OVERRUN_OK (1u << 1)
#define RX_MPDU_MFLG2_PAD 0x20

/* scan */
typedef struct { u16 offset, len; } PK scan_seg;
typedef struct { scan_seg mac_header, band_data[3], common_data; u8 buf[512]; } PK scan_probe_req;
typedef struct { u8 id, len; u8 ssid[32]; } PK scan_ssid;
typedef struct { u32 flags; u8 channel_num, band, iter_count, iter_interval; } PK scan_chan_cfg;        /* "v2" member */
typedef struct {
    u16 flags; u8 rsvd, scan_start_mac_id; u8 active_dwell[2]; u8 adwell_default_2g, adwell_default_5g, adwell_default_social_chn, flags2;
    u16 adwell_max_budget; u32 max_out_of_time[2], suspend_time[2], scan_priority; u8 passive_dwell[2], num_of_fragments[2];
} PK scan_general;                            /* v10 (flags2 is reserved there) and v11 */
typedef struct { u8 flags, count, n_aps_override[2]; scan_chan_cfg ch[67]; } PK scan_channels;
typedef struct { struct { u16 interval; u8 iter_count, rsvd; } PK schedule[2]; u16 delay, rsvd; } PK scan_periodic;
typedef struct { scan_probe_req preq; u8 short_ssid_num, bssid_num; u16 rsvd; scan_ssid direct_scan[20]; u32 short_ssid[8]; u8 bssid_array[16][6]; } PK scan_probe;
typedef struct { u32 uid, ooc_priority; scan_general general; scan_channels channels; scan_periodic periodic; scan_probe probe; } PK scan_req_umac;   /* v14 / v17 */
typedef struct { u32 uid; u8 last_schedule, last_iter, status, ebs_status; u32 time_from_last_iter, rsvd; } PK scan_complete;
typedef struct { u8 enable_cam_mode, enable_promiscuous_mode, bcast_sta_id, rsvd; u32 tx_chains, rx_chains; } PK scan_config;
#define SCAN_GEN_PASS_ALL (1u << 1)
#define SCAN_GEN_NTFY_ITER_COMPLETE (1u << 2)
#define SCAN_GEN_ADAPTIVE_DWELL (1u << 7)
#define SCAN_GEN_FORCE_PASSIVE (1u << 11)
#define SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER (1u << 5)
#define SCAN_PRIORITY_EXT_6 6

typedef struct { u32 mac_id, consec_since_last_rx, consec_missed, num_expected, num_recvd; } PK missed_beacons_notif;

/* ---- the device ------------------------------------------------------------------------ */
typedef struct iwl_cfg {
    u16 device;                       /* PCI device id (vendor 0x8086) */
    const char *name;
    const char *fw_prefix;            /* "iwlwifi-cc-a0-": the highest supported -NN.ucode found is used */
    const char *fw_prefix2;           /* another name the same hardware may need (CNVi: depends on the chipset stepping) */
    const char *pnvm;                 /* gen3: "iwlwifi-ty-a0-gf-a0.pnvm" or NULL */
    u8  gen3, cnvi;
    u16 mac_addr_csr;                 /* CSR base of the MAC address */
} iwl_cfg;
#define IWL_FW_API_MAX 77
#define IWL_FW_API_MIN 59

typedef struct iwl_softc {
    const iwl_cfg *cfg;
    void *os;                         /* kernel: pci_dev_t; host: the simulator */
    volatile u8 *regs;
    wifi_dev wd;
    iwl_fw fw;
    u8 *pnvm; u32 pnvm_len;
    u32 hw_rev, hw_rf_id;
    u32 umac_prph_offset, prph_mask;
    int irq_mode;                     /* 0 polled, 1 MSI/INTx */
    /* DMA */
    ctxt_info *ctxt; ctxt_info_gen3 *ctxt3; prph_scratch *scratch; u8 *prph_info; u8 *iml_dma; u8 *pnvm_dma;
    u64 ctxt_phys, scratch_phys, prph_info_phys, iml_phys, pnvm_phys;
    void *sec_dma[IWL_MAX_SECTIONS]; u64 sec_phys[IWL_MAX_SECTIONS]; int n_sec_dma;
    void *rx_free; u64 rx_free_phys;  /* u64[RX_RING] (gen2) or rx_transfer_desc[RX_RING] (gen3) */
    void *rx_used; u64 rx_used_phys;
    void *rx_stat; u64 rx_stat_phys;
    u8 *rx_buf; u64 rx_buf_phys;      /* RX_RING buffers of RX_BUF bytes */
    int rx_cur;
    iwl_txq txq[2];                   /* 0: commands, 1: all frames (station 0, TID 15) */
    int txq_frames_ready;
    /* state */
    int started, alive, init_complete, fw_error, rfkill, dead;
    u32 error_tbl[2], umac_error_tbl;
    u8  nvm_mac[6]; u32 sku, tx_chains, rx_chains, valid_tx, valid_rx;
    int rate_v2, tx_gen3_cmd, rx_v3;
    /* command in flight */
    int service_depth; u32 rx_off;
    int cmd_wait_idx; u32 cmd_wait_id; int cmd_done, cmd_failed; u8 cmd_resp[1600]; int cmd_resp_len;
    u32 last_cmd_id; int last_cmd_len; int cmds_sent;
    /* notifications a caller waits for */
    int scan_running; u32 scan_uid;
    int session_prot_started, pnvm_done;
    u32 sku_id[3];
    /* frames and events for the 802.11 stack, handed over only from the top level of service() */
    u8 *defer_buf; int defer_head, defer_tail; struct { u16 len; s8 rssi; u8 chan; u32 time; } defer[64];
    int ev_scan_done, ev_beacon_loss, restarts;
    /* contexts */
    int phy_active, mac_active, binding_active, sta_active, assoc;
    u8  bssid[6]; int chan, band;
    u32 intr_count, rx_frames, tx_frames, tx_done, tx_failed, rx_crc_err, notif_unknown;
    int verbose;
} iwl_softc;

/* iwl_fw.c */
int  iwl_fw_parse(iwl_fw *fw, u8 *file, u32 len, const char *name);       /* 0 ok */
int  iwl_fw_capa(const iwl_fw *fw, int bit);
int  iwl_fw_api(const iwl_fw *fw, int bit);
int  iwl_fw_cmd_ver(const iwl_fw *fw, u32 wide_id);                       /* CMD_VER_UNKNOWN if not listed */
int  iwl_fw_notif_ver(const iwl_fw *fw, u32 wide_id);
int  iwl_pnvm_find(const u8 *file, u32 len, u32 hw_rev, const u32 sku_id[3], const u8 **data, u32 *dlen, u8 *tmp, u32 tmp_max);

/* iwl_trans.c */
u32  iwl_rd(iwl_softc *sc, u32 reg);
void iwl_wr(iwl_softc *sc, u32 reg, u32 v);
int  iwl_nic_lock(iwl_softc *sc);
void iwl_nic_unlock(iwl_softc *sc);
u32  iwl_read_prph(iwl_softc *sc, u32 addr);
void iwl_write_prph(iwl_softc *sc, u32 addr, u32 v);
int  iwl_read_mem(iwl_softc *sc, u32 addr, u32 *out, int words);
int  iwl_trans_start(iwl_softc *sc);                                      /* reset, rings, hand over the firmware, wait for "alive" */
void iwl_trans_stop(iwl_softc *sc);
void iwl_trans_service(iwl_softc *sc);                                    /* interrupt causes + the RX ring */
int  iwl_cmd(iwl_softc *sc, u32 id, const void *data, int len, void *resp, int resp_max);   /* response length, or < 0 */
int  iwl_cmd_status(iwl_softc *sc, u32 id, const void *data, int len, u32 *status);
int  iwl_wait(iwl_softc *sc, int *flag, int ms);                          /* 0 when *flag becomes non-zero */
int  iwl_txq_enable(iwl_softc *sc, int sta_id, int tid);
int  iwl_tx_frame(iwl_softc *sc, const u8 *frame, int len, u32 flags);
void iwl_dump_error(iwl_softc *sc);
/* iwl_mvm.c */
void iwl_rx_notif(iwl_softc *sc, const iwl_rx_packet *pkt, int len);     /* everything that is not a command response */
int  iwl_mvm_up(iwl_softc *sc);                                           /* firmware start to "ready to scan" */
int  iwl_attach(iwl_softc *sc);                                           /* whole bring-up + wifi_attach */
extern const iwl_cfg iwl_cfgs[];
const iwl_cfg *iwl_find_cfg(u16 device);
extern const wifi_ops iwl_wifi_ops;

/* the environment (iwl_pci.c in the kernel, tests/net/wifi/iwlsim.c on the host) */
u32   iwl_os_read32(iwl_softc *sc, u32 reg);
void  iwl_os_write32(iwl_softc *sc, u32 reg, u32 v);
void *iwl_os_dma_alloc(iwl_softc *sc, size_t bytes, u64 *phys);           /* zeroed, page aligned */
void  iwl_os_sleep_ms(iwl_softc *sc, int ms);                             /* may let other things run */
void  iwl_os_udelay(iwl_softc *sc, int us);
int   iwl_os_read_file(iwl_softc *sc, const char *name, u8 **data, u32 *len);   /* from C:\PORTALS\FIRMWARE; 0 ok */
void  iwl_os_free_file(iwl_softc *sc, u8 *data);

#define ILOG(...) kprintf("[iwl] " __VA_ARGS__)
#define IDBG(...) do { if (sc->verbose) kprintf("[iwl] " __VA_ARGS__); } while (0)
#endif
