/* dw_i2c.h - the Synopsys DesignWare I2C controller core (dw_i2c.c). */
#ifndef PORTALS_DW_I2C_H
#define PORTALS_DW_I2C_H
#include "i2c.h"

/* registers (offsets in the controller's memory window) */
#define DW_IC_CON            0x00
#define DW_IC_TAR            0x04
#define DW_IC_DATA_CMD       0x10
#define DW_IC_SS_SCL_HCNT    0x14
#define DW_IC_SS_SCL_LCNT    0x18
#define DW_IC_FS_SCL_HCNT    0x1C
#define DW_IC_FS_SCL_LCNT    0x20
#define DW_IC_INTR_STAT      0x2C
#define DW_IC_INTR_MASK      0x30
#define DW_IC_RAW_INTR_STAT  0x34
#define DW_IC_RX_TL          0x38
#define DW_IC_TX_TL          0x3C
#define DW_IC_CLR_INTR       0x40
#define DW_IC_CLR_TX_ABRT    0x54
#define DW_IC_CLR_STOP_DET   0x60
#define DW_IC_ENABLE         0x6C
#define DW_IC_STATUS         0x70
#define DW_IC_TXFLR          0x74
#define DW_IC_RXFLR          0x78
#define DW_IC_SDA_HOLD       0x7C
#define DW_IC_TX_ABRT_SOURCE 0x80
#define DW_IC_ENABLE_STATUS  0x9C
#define DW_IC_COMP_PARAM_1   0xF4
#define DW_IC_COMP_VERSION   0xF8
#define DW_IC_COMP_TYPE      0xFC
#define DW_COMP_TYPE_VALUE   0x44570140     /* "DW" + 0x0140 */
/* Intel LPSS private registers behind the DesignWare block */
#define LPSS_PRIV_RESETS     0x204          /* bits 0-1: function out of reset, bit 2: DMA */
#define LPSS_PRIV_RESETS_BYT 0x804          /* Bay Trail / Cherry Trail */

#define DW_CON_MASTER     0x01
#define DW_CON_SPEED_STD  0x02
#define DW_CON_SPEED_FAST 0x04
#define DW_CON_10BIT      0x10
#define DW_CON_RESTART_EN 0x20
#define DW_CON_SLAVE_DIS  0x40
#define DW_CMD_READ    0x100
#define DW_CMD_STOP    0x200
#define DW_CMD_RESTART 0x400
#define DW_STAT_ACTIVITY 0x01
#define DW_STAT_TFNF     0x02
#define DW_STAT_TFE      0x04
#define DW_STAT_RFNE     0x08
#define DW_STAT_MST_ACT  0x20
#define DW_INT_RX_OVER  0x002
#define DW_INT_TX_ABRT  0x040
#define DW_INT_STOP_DET 0x200

typedef struct dw_i2c {
    i2c_bus bus;
    /* register access: the kernel maps the window (base); the host tests supply rd/wr */
    volatile u8 *base;
    u32  (*rd)(struct dw_i2c *d, u32 off);
    void (*wr)(struct dw_i2c *d, u32 off, u32 v);
    void *io_ctx;
    u32 clk_hz;                             /* input clock (133 MHz on LPSS since Skylake, 100 MHz before) */
    u32 tx_depth, rx_depth;
    u32 ss_hcnt, ss_lcnt, fs_hcnt, fs_lcnt, sda_hold;   /* 0: keep the firmware's / compute from clk_hz */
    u32 version;
    u32 last_abort;                         /* IC_TX_ABRT_SOURCE of the last failed transfer */
    int resets_off;                         /* LPSS private reset register (0: none) */
    u32 timeout_ms;
} dw_i2c;

/* Check the component type, take the block out of reset, program the
 * timing, register the bus. 0 ok. */
I2C_API int dw_i2c_init(dw_i2c *d);
#endif
